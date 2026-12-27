#include "batchrename.h"

// Submodule includes
#include "container/flat_map.hpp"


DISABLE_COMPILER_WARNINGS
#include <QHash>
RESTORE_COMPILER_WARNINGS

#include <algorithm>
#include <functional>
#include <utility>

namespace {

[[nodiscard]] QString withLetterCase(const QString& text, const LetterCase letterCase)
{
	using enum LetterCase;
	switch (letterCase)
	{
	case Unchanged: return text;
	case Lower: return text.toLower();
	case Upper: return text.toUpper();
	case Title:
	{
		QString result = text.toLower();
		bool wordStart = true;
		for (QChar& c : result)
		{
			if (wordStart)
				c = c.toUpper();
			wordStart = !c.isLetterOrNumber() && c != u'\'';
		}
		return result;
	}
	}
	return text;
}

// "N2-5", "N3", "N2-": a 1-based inclusive range of the name. nullopt for any other token.
[[nodiscard]] std::optional<QString> nameRange(const QStringView token, const QString& name)
{
	static const QRegularExpression rangeToken{ QStringLiteral("^N(\\d+)(-(\\d*))?$") };
	const QRegularExpressionMatch match = rangeToken.matchView(token);
	if (!match.hasMatch())
		return std::nullopt;

	const qsizetype first = match.capturedView(1).toLongLong();
	if (first < 1)
		return std::nullopt;

	qsizetype last = first;
	if (match.hasCaptured(2))
		last = match.capturedView(3).isEmpty() ? name.size() : match.capturedView(3).toLongLong();
	return name.mid(first - 1, std::max<qsizetype>(0, last - first + 1));
}

[[nodiscard]] std::optional<QString> tokenValue(const QStringView token, const BatchRenameSource& source, const QString& counter)
{
	if (token.size() != 1)
		return nameRange(token, source.name);

	switch (token[0].unicode())
	{
	case 'N': return source.name;
	case 'E': return source.extension;
	case 'P': return source.parentFolderName;
	case 'C': return counter;
	case 'Y': return source.modificationTime.toString(QStringLiteral("yyyy"));
	case 'M': return source.modificationTime.toString(QStringLiteral("MM"));
	case 'D': return source.modificationTime.toString(QStringLiteral("dd"));
	case 'h': return source.modificationTime.toString(QStringLiteral("hh"));
	case 'm': return source.modificationTime.toString(QStringLiteral("mm"));
	case 's': return source.modificationTime.toString(QStringLiteral("ss"));
	default: return std::nullopt;
	}
}

[[nodiscard]] QString expandMask(const QString& mask, const BatchRenameSource& source, const QString& counter)
{
	QString result;
	for (qsizetype i = 0; i < mask.size();)
	{
		if (mask[i] == u'[')
		{
			if (const qsizetype close = mask.indexOf(u']', i + 1); close >= 0)
			{
				if (const auto value = tokenValue(QStringView{ mask }.sliced(i + 1, close - i - 1), source, counter))
				{
					result += *value;
					i = close + 1;
					continue;
				}
			}
		}

		result += mask[i++];
	}
	return result;
}

} // namespace

CBatchRenamePattern::CBatchRenamePattern(BatchRenameRules rules) :
	_rules{ std::move(rules) },
	_findRegex{ _rules.findIsRegex ? _rules.find : QString{},
		_rules.findIsCaseSensitive ? QRegularExpression::NoPatternOption : QRegularExpression::CaseInsensitiveOption }
{
}

QString CBatchRenamePattern::findPatternError() const
{
	return _findRegex.isValid() ? QString{} : _findRegex.errorString();
}

QString CBatchRenamePattern::newName(const BatchRenameSource& source, const int index) const
{
	const qint64 counterValue = qint64{ _rules.counterStart } + qint64{ index } * _rules.counterStep;
	const QString counter = QString::number(counterValue).rightJustified(_rules.counterDigits, u'0');

	QString result = withLetterCase(expandMask(_rules.nameMask, source, counter), _rules.letterCase);
	const LetterCase extensionCase = _rules.letterCase == LetterCase::Title ? LetterCase::Lower : _rules.letterCase;
	if (const QString extension = withLetterCase(expandMask(_rules.extensionMask, source, counter), extensionCase); !extension.isEmpty())
	{
		result += u'.';
		result += extension;
	}

	if (_rules.find.isEmpty())
		return result;

	if (!_rules.findIsRegex)
		return result.replace(_rules.find, _rules.replaceWith, _rules.findIsCaseSensitive ? Qt::CaseSensitive : Qt::CaseInsensitive);

	if (_findRegex.isValid())
		result.replace(_findRegex, _rules.replaceWith);
	return result;
}

// Equal for the spellings that the mainstream filesystems treat as one name.
// A wrong guess for a filesystem costs extra rename attempts, never a wrong rename: inlineRename() checks the disk.
[[nodiscard]] static QString foldedPath(const CEntryPath& path)
{
#if defined(_WIN32) || defined(__APPLE__)
	return path.value().normalized(QString::NormalizationForm_C).toCaseFolded();
#else
	return path.value();
#endif
}

// Returns false when shouldContinue stopped the batch
[[nodiscard]] static bool renameItemsOfOneLevel(const std::vector<BatchRenameItem>& items, std::vector<size_t> pending,
	std::vector<std::optional<InlineRenameResult>>& results, const std::function<bool()>& shouldContinue)
{
	// Another pass follows any pass that renamed something: the waiting lookup can miss an item, see foldedPath().
	for (bool renamedAny = true; renamedAny && !pending.empty();)
	{
		renamedAny = false;
		QHash<QString, size_t> waitingForName; // foldedPath() of the taken target -> the item waiting for it

		for (size_t item : pending)
		{
			while (true)
			{
				if (!shouldContinue())
					return false;

				const BatchRenameItem& current = items[item];
				// Rejected: the new name is taken
				const InlineRenameResult& result = results[item].emplace(inlineRename(current.source, current.newName, InlineRenameReplacement::Never));
				if (result.status == InlineRenameStatus::Rejected)
				{
					waitingForName.insert(foldedPath(current.source.parent().child(current.newName)), item);
					break;
				}

				if (result.status != InlineRenameStatus::Renamed)
					break;

				renamedAny = true;
				// The old name is free now, so the item waiting for it goes next
				const auto waiting = waitingForName.constFind(foldedPath(current.source));
				if (waiting == waitingForName.cend())
					break;

				item = *waiting;
				waitingForName.erase(waiting);
			}
		}

		std::erase_if(pending, [&results](const size_t item) { return results[item]->status != InlineRenameStatus::Rejected; });
	}

	return true;
}

std::vector<std::optional<InlineRenameResult>> batchRename(const std::vector<BatchRenameItem>& items, const std::function<bool()>& shouldContinue)
{
	// Deepest level first: renaming a folder moves the items under it away from their source paths
	flat_map<qsizetype, std::vector<size_t>, std::greater<>> itemsByDepth;
	// Separators counted: comparable within one root, the only place where an item can be under another
	for (size_t i = 0; i < items.size(); ++i)
		itemsByDepth[items[i].source.value().count(u'/')].push_back(i);

	std::vector<std::optional<InlineRenameResult>> results(items.size());
	// One level at a time: an item frees a name only in its own folder, which is on the same level
	for (auto&& [depth, itemsOfLevel] : itemsByDepth)
	{
		if (!renameItemsOfOneLevel(items, std::move(itemsOfLevel), results, shouldContinue))
			break;
	}

	return results;
}
