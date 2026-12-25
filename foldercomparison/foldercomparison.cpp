#include "foldercomparison.h"

#include "filecontentcomparison.h"

#include "directoryscan/directoryscanner.h"
#include "qt_paths.hpp" // thin_io

#include "paths/pathsyntax.h"


// Submodule includes
#include "assert/advanced_assert.h"
#include "compiler/compiler_warnings_control.h"
#include "qtcore_helpers/qstring_hash.hpp" // qtutils


DISABLE_COMPILER_WARNINGS
#include <3rdparty/ankerl/unordered_dense.h>

#include <QString>
#include <QStringBuilder>
RESTORE_COMPILER_WARNINGS

#include <algorithm>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace {

struct SideEntry {
	QString relativePath;
	std::optional<uint64_t> fileSize; // Regular files only
	bool isDirectory = false;
};

template <typename Value>
using RelativePathMap = ankerl::unordered_dense::map<QString, Value, QStringHash, std::equal_to<>>;

// '/'-separated, ending with '/'
QString rootPrefix(const QString& root)
{
	const QString path = normalizedAbsolutePath(root);
	assert_r(!path.isEmpty());
	return withTrailingSeparator(path);
}

// In the order of the scan
std::vector<SideEntry> enumerateSide(const QString& prefix, const std::atomic<bool>& abort)
{
	std::vector<SideEntry> entries;

	scanDirectory(prefix, [&entries, &prefix](const QString& parentPath, const thin_io::directory_entry& item, bool /*reachedThroughLink*/) {
		assert_debug_only(parentPath.startsWith(prefix));

		const thin_io::entry_status& status = followedStatus(item);

		SideEntry entry;
		entry.relativePath = parentPath.mid(prefix.length()) % thin_io::to_qstring(item.name);
		entry.isDirectory = status.attributes.kind == thin_io::entry_kind::directory;
		if (status.attributes.kind == thin_io::entry_kind::regular_file)
			entry.fileSize = status.logical_size.value_or(0);

		entries.push_back(std::move(entry));
	}, abort);

	return entries;
}

// Pairs up entries across filesystems that disagree on letter case or on Unicode normalization.
QString foldedKey(const QString& relativePath)
{
	return relativePath.normalized(QString::NormalizationForm_C).toCaseFolded();
}

FolderComparisonEntry pairedEntry(const SideEntry& left, const SideEntry& right, const EntryDifference status)
{
	FolderComparisonEntry entry;
	entry.relativePath = left.relativePath;
	entry.status = status;
	entry.leftSize = left.fileSize;
	entry.rightSize = right.fileSize;
	return entry;
}

FolderComparisonEntry singleSidedEntry(const SideEntry& side, const EntryDifference status)
{
	assert_debug_only(status == EntryDifference::OnlyInLeft || status == EntryDifference::OnlyInRight);

	FolderComparisonEntry entry;
	entry.relativePath = side.relativePath;
	entry.status = status;
	(status == EntryDifference::OnlyInLeft ? entry.leftSize : entry.rightSize) = side.fileSize;
	return entry;
}

} // namespace

FolderComparisonResult compareFolders(const QString& leftRoot, const QString& rightRoot, const PairingMode pairingMode,
	const std::atomic<bool>& abort, const std::function<void (int percent)>& onProgress)
{
	FolderComparisonResult result;

	const QString leftPrefix = rootPrefix(leftRoot), rightPrefix = rootPrefix(rightRoot);
	const std::vector<SideEntry> left = enumerateSide(leftPrefix, abort);
	const std::vector<SideEntry> right = enumerateSide(rightPrefix, abort);
	if (abort)
	{
		result.aborted = true;
		return result;
	}

	std::vector<std::pair<const SideEntry*, const SideEntry*>> contentCandidates; // Into left and right
	uint64_t totalCandidateBytes = 0;

	const auto classifyPair = [&](const SideEntry& l, const SideEntry& r) {
		if (l.isDirectory && r.isDirectory)
			return; // The same shape at this level; anything differing below is an entry in its own right

		// An entry that is neither a directory nor a regular file counts as empty here; the content comparison then fails on it.
		const uint64_t leftBytes = l.fileSize.value_or(0);
		if (l.isDirectory != r.isDirectory || leftBytes != r.fileSize.value_or(0))
		{
			result.differences.push_back(pairedEntry(l, r, EntryDifference::Different));
			return;
		}

		totalCandidateBytes += leftBytes;
		contentCandidates.emplace_back(&l, &r);
	};

	std::vector<bool> rightPaired(right.size());
	RelativePathMap<size_t> rightIndexByPath;
	rightIndexByPath.reserve(right.size());
	for (size_t i = 0; i < right.size(); ++i)
	{
		// POSIX names that are not valid UTF-8 can decode to one path. On either side, only the first entry with a path counts.
		if (!rightIndexByPath.try_emplace(right[i].relativePath, i).second)
			rightPaired[i] = true;
	}

	std::vector<const SideEntry*> unpairedLeft;
	// In the order of the scan: the contents are compared in this order later
	for (const SideEntry& entry : left)
	{
		const auto counterpart = rightIndexByPath.find(entry.relativePath);
		if (counterpart == rightIndexByPath.end())
		{
			unpairedLeft.push_back(&entry);
			continue;
		}

		const size_t rightIndex = counterpart->second;
		if (rightPaired[rightIndex])
			continue; // Another entry with this path came first

		rightPaired[rightIndex] = true;
		classifyPair(entry, right[rightIndex]);
	}

	// Path order decides which of several left entries that fold to one path gets the right entry: the scan's order depends on the filesystem
	std::ranges::stable_sort(unpairedLeft, {}, &SideEntry::relativePath);
	const auto repeated = std::ranges::unique(unpairedLeft, {}, &SideEntry::relativePath);
	unpairedLeft.erase(repeated.begin(), repeated.end());

	// Only what the exact pass left over is folded, so that two entries differing just in case on a case-sensitive
	// filesystem still pair with their true counterparts rather than with each other.
	RelativePathMap<std::optional<size_t>> foldedRight; // Folded path -> the one unpaired right entry it stands for; empty when several do
	if (pairingMode == PairingMode::FoldCaseAndNormalization && !unpairedLeft.empty())
	{
		for (size_t i = 0; i < right.size(); ++i)
		{
			if (rightPaired[i])
				continue;

			const auto [it, inserted] = foldedRight.try_emplace(foldedKey(right[i].relativePath), i);
			if (!inserted)
				it->second.reset();
		}
	}

	for (const SideEntry* const entry : unpairedLeft)
	{
		const auto foldedIt = foldedRight.empty() ? foldedRight.end() : foldedRight.find(foldedKey(entry->relativePath));
		if (foldedIt == foldedRight.end() || !foldedIt->second)
		{
			// No counterpart, or several equally plausible ones - refuse to guess
			result.differences.push_back(singleSidedEntry(*entry, EntryDifference::OnlyInLeft));
			continue;
		}

		const size_t rightIndex = *foldedIt->second;
		rightPaired[rightIndex] = true;
		classifyPair(*entry, right[rightIndex]);
		foldedRight.erase(foldedIt);
	}

	for (size_t i = 0; i < right.size(); ++i)
	{
		if (!rightPaired[i])
			result.differences.push_back(singleSidedEntry(right[i], EntryDifference::OnlyInRight));
	}

	CFileContentComparer comparer;
	uint64_t comparedBytes = 0;
	for (const auto& [leftEntry, rightEntry] : contentCandidates)
	{
		if (abort)
		{
			result.aborted = true;
			break;
		}

		const auto comparison = comparer.compare(leftPrefix % leftEntry->relativePath,
			rightPrefix % rightEntry->relativePath, abort, [&](uint64_t bytesCompared) {
				comparedBytes += bytesCompared;
				if (onProgress)
					onProgress(static_cast<int>(comparedBytes * 100 / totalCandidateBytes)); // Non-zero whenever any bytes get reported
			});

		switch (comparison)
		{
		case ContentComparisonResult::Equal:
			++result.identicalFiles;
			break;
		case ContentComparisonResult::Different:
		case ContentComparisonResult::StreamsDiffer:
			result.differences.push_back(pairedEntry(*leftEntry, *rightEntry, EntryDifference::Different));
			break;
		case ContentComparisonResult::Error:
			result.differences.push_back(pairedEntry(*leftEntry, *rightEntry, EntryDifference::ComparisonFailed));
			break;
		case ContentComparisonResult::Aborted:
			result.aborted = true;
			break;
		}

		if (result.aborted)
			break;
	}

	std::sort(result.differences.begin(), result.differences.end(),
		[](const FolderComparisonEntry& a, const FolderComparisonEntry& b) { return a.relativePath < b.relativePath; });

	return result;
}
