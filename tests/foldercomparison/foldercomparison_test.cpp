#include "foldercomparison/foldercomparison.h"
#ifdef _WIN32
#include "stream_helpers.hpp"
#endif


// Submodule includes
#include "compiler/compiler_warnings_control.h"
#include "qtcore_helpers/qstring_helpers.hpp"


DISABLE_COMPILER_WARNINGS
#include "qtcore_helpers/catch_qt.hpp" // qtutils

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStringBuilder>
#include <QTemporaryDir>
RESTORE_COMPILER_WARNINGS

#include <algorithm>

namespace {

void writeFile(const QString& path, const QByteArray& contents)
{
	REQUIRE(QDir{}.mkpath(QFileInfo{ path }.absolutePath()));
	QFile file{ path };
	REQUIRE(file.open(QFile::WriteOnly));
	REQUIRE(file.write(contents) == contents.size());
}

// The one entry a root holds, named as the filesystem actually stored it rather than as it was asked for: macOS
// renormalizes names on create, so what went in is not always what comes back.
QString soleStoredName(const QString& dir)
{
	const QStringList entries = QDir{ dir }.entryList(QDir::Files | QDir::Hidden | QDir::System);
	REQUIRE(entries.size() == 1);
	return entries.front();
}

const FolderComparisonEntry* findEntry(const FolderComparisonResult& result, const QString& relativePath)
{
	const auto it = std::find_if(result.differences.begin(), result.differences.end(),
		[&relativePath](const FolderComparisonEntry& entry) { return entry.relativePath == relativePath; });

	return it != result.differences.end() ? &(*it) : nullptr;
}

} // namespace

TEST_CASE("compareFolders: identical trees", "[foldercomparison]")
{
	QTemporaryDir left, right;
	REQUIRE(left.isValid());
	REQUIRE(right.isValid());

	const auto populate = [](const QString& root) {
		writeFile(root % "/a.bin", QByteArray(1000, 'a'));
		writeFile(root % "/sub/b.bin", QByteArray(2000, 'b'));
		writeFile(root % "/sub/deeper/empty.bin", QByteArray{});
	};

	populate(left.path());
	populate(right.path());

	const auto result = compareFolders(left.path(), right.path());

	CHECK(result.differences.empty());
	CHECK(result.identicalFiles == 3);
	CHECK_FALSE(result.aborted);
}

TEST_CASE("compareFolders: entries present on one side only", "[foldercomparison]")
{
	QTemporaryDir left, right;
	REQUIRE(left.isValid());
	REQUIRE(right.isValid());

	writeFile(left.path() % "/shared.bin", QByteArray(10, 'x'));
	writeFile(right.path() % "/shared.bin", QByteArray(10, 'x'));
	writeFile(left.path() % "/onlyleft/nested.bin", QByteArray(5, 'l'));
	writeFile(right.path() % "/onlyright.bin", QByteArray(5, 'r'));

	const auto result = compareFolders(left.path(), right.path());

	CHECK(result.identicalFiles == 1);
	CHECK(result.differences.size() == 3); // The unique directory, its one descendant, and the unique file

	const auto* uniqueDir = findEntry(result, QSL("onlyleft"));
	REQUIRE(uniqueDir != nullptr);
	CHECK(uniqueDir->status == EntryDifference::OnlyInLeft);
	CHECK(!uniqueDir->leftSize);

	const auto* nested = findEntry(result, QSL("onlyleft/nested.bin"));
	REQUIRE(nested != nullptr);
	CHECK(nested->status == EntryDifference::OnlyInLeft);
	CHECK(nested->leftSize == 5);

	const auto* uniqueFile = findEntry(result, QSL("onlyright.bin"));
	REQUIRE(uniqueFile != nullptr);
	CHECK(uniqueFile->status == EntryDifference::OnlyInRight);
	CHECK(uniqueFile->rightSize == 5);
	CHECK(!uniqueFile->leftSize);
}

TEST_CASE("compareFolders: files that differ", "[foldercomparison]")
{
	QTemporaryDir left, right;
	REQUIRE(left.isValid());
	REQUIRE(right.isValid());

	writeFile(left.path() % "/samesize.bin", QByteArray(1000, 'a'));
	writeFile(right.path() % "/samesize.bin", QByteArray(1000, 'b'));
	writeFile(left.path() % "/othersize.bin", QByteArray(1000, 'c'));
	writeFile(right.path() % "/othersize.bin", QByteArray(999, 'c'));

	const auto result = compareFolders(left.path(), right.path());

	CHECK(result.identicalFiles == 0);
	CHECK(result.differences.size() == 2);

	const auto* sameSize = findEntry(result, QSL("samesize.bin"));
	REQUIRE(sameSize != nullptr);
	CHECK(sameSize->status == EntryDifference::Different);
	CHECK(sameSize->leftSize == 1000);
	CHECK(sameSize->rightSize == 1000);

	const auto* otherSize = findEntry(result, QSL("othersize.bin"));
	REQUIRE(otherSize != nullptr);
	CHECK(otherSize->status == EntryDifference::Different);
	CHECK(otherSize->rightSize == 999);
}

#ifdef _WIN32
TEST_CASE("compareFolders: files that differ only in their alternate data streams differ", "[foldercomparison][streams]")
{
	QTemporaryDir left, right;
	REQUIRE(left.isValid());
	REQUIRE(right.isValid());

	for (const QString& root : { left.path(), right.path() })
	{
		writeFile(root % "/same.bin", QByteArray(100, 'a'));
		writeFile(root % "/streams.bin", QByteArray(100, 'b'));
	}
	if (!volumeHasAlternateStreams(left.path() % "/same.bin"))
	{
		WARN("The test filesystem has no alternate data streams");
		return;
	}
	for (const QString& root : { left.path(), right.path() })
		writeFile(root % "/same.bin:stream", QByteArray{ "stream" });
	writeFile(left.path() % "/streams.bin:stream", QByteArray{ "stream" });

	const auto result = compareFolders(left.path(), right.path());

	CHECK(result.identicalFiles == 1);
	CHECK(result.differences.size() == 1);
	const auto* streams = findEntry(result, QSL("streams.bin"));
	REQUIRE(streams != nullptr);
	CHECK(streams->status == EntryDifference::Different);
}
#endif

TEST_CASE("compareFolders: a file against a directory of the same name", "[foldercomparison]")
{
	QTemporaryDir left, right;
	REQUIRE(left.isValid());
	REQUIRE(right.isValid());

	writeFile(left.path() % "/item", QByteArray(10, 'x'));
	writeFile(right.path() % "/item/inner.bin", QByteArray(3, 'y'));

	const auto result = compareFolders(left.path(), right.path());

	const auto* item = findEntry(result, QSL("item"));
	REQUIRE(item != nullptr);
	CHECK(item->status == EntryDifference::Different);
	CHECK(item->leftSize == 10);
	CHECK(!item->rightSize);

	const auto* inner = findEntry(result, QSL("item/inner.bin"));
	REQUIRE(inner != nullptr);
	CHECK(inner->status == EntryDifference::OnlyInRight);
}

TEST_CASE("compareFolders: pairing of names that differ only in letter case", "[foldercomparison]")
{
	QTemporaryDir left, right;
	REQUIRE(left.isValid());
	REQUIRE(right.isValid());

	writeFile(left.path() % "/File.txt", QByteArray(50, 'z'));
	writeFile(right.path() % "/file.txt", QByteArray(50, 'z'));

	{
		const auto result = compareFolders(left.path(), right.path(), PairingMode::FoldCaseAndNormalization);

		CHECK(result.differences.empty());
		CHECK(result.identicalFiles == 1);
	}

	{
		// Exact is the default: a name spelled differently counts as a difference, which is what makes the comparison
		// usable for asserting that an operation produced precisely the expected tree.
		const auto result = compareFolders(left.path(), right.path());

		CHECK(result.identicalFiles == 0);
		REQUIRE(result.differences.size() == 2);

		const auto* onlyLeft = findEntry(result, QSL("File.txt"));
		REQUIRE(onlyLeft != nullptr);
		CHECK(onlyLeft->status == EntryDifference::OnlyInLeft);

		const auto* onlyRight = findEntry(result, QSL("file.txt"));
		REQUIRE(onlyRight != nullptr);
		CHECK(onlyRight->status == EntryDifference::OnlyInRight);
	}
}

TEST_CASE("compareFolders: pairing of names in different Unicode normalization forms", "[foldercomparison]")
{
	QTemporaryDir left, right;
	REQUIRE(left.isValid());
	REQUIRE(right.isValid());

	// The same glyph twice: precomposed U+00E9, then "e" plus combining acute U+0301. Assembled from code points
	// deliberately - written literally the two are indistinguishable on screen, and an editor or tool could
	// renormalize one into the other without anyone noticing.
	const QString precomposed = QStringLiteral("caf") % QChar{ 0x00E9 } % QStringLiteral(".bin");
	const QString decomposed = QStringLiteral("cafe") % QChar{ 0x0301 } % QStringLiteral(".bin");

	writeFile(left.path() % '/' % precomposed, QByteArray(40, 'u'));
	writeFile(right.path() % '/' % decomposed, QByteArray(40, 'u'));

	const QString storedOnTheLeft = soleStoredName(left.path()), storedOnTheRight = soleStoredName(right.path());
	if (storedOnTheLeft == storedOnTheRight)
	{
		// Nothing to test: this filesystem normalizes on create, so the two forms cannot coexist as distinct names.
		WARN("Filenames are normalized by this filesystem; the two normalization forms are indistinguishable here");
		return;
	}

	{
		const auto result = compareFolders(left.path(), right.path(), PairingMode::FoldCaseAndNormalization);

		CHECK(result.differences.empty());
		CHECK(result.identicalFiles == 1);
	}

	{
		const auto result = compareFolders(left.path(), right.path());

		CHECK(result.identicalFiles == 0);
		REQUIRE(result.differences.size() == 2);

		const auto* onlyLeft = findEntry(result, storedOnTheLeft);
		REQUIRE(onlyLeft != nullptr);
		CHECK(onlyLeft->status == EntryDifference::OnlyInLeft);

		const auto* onlyRight = findEntry(result, storedOnTheRight);
		REQUIRE(onlyRight != nullptr);
		CHECK(onlyRight->status == EntryDifference::OnlyInRight);
	}
}

TEST_CASE("compareFolders: several names that fold to one on the other side", "[foldercomparison]")
{
	QTemporaryDir several, one;
	REQUIRE(several.isValid());
	REQUIRE(one.isValid());

	// The first letter and the form of the last one differ, so that both can exist on a filesystem that ignores case.
	// NTFS lists the lowercase name first, path order puts the uppercase one first.
	const QString precomposed = QStringLiteral("caf") % QChar{ 0x00E9 }, decomposed = QStringLiteral("cafe") % QChar{ 0x0301 };
	const QString firstInPathOrder = 'Z' % precomposed, second = 'z' % decomposed;
	writeFile(several.path() % '/' % firstInPathOrder, QByteArray(40, 'u'));
	writeFile(several.path() % '/' % second, QByteArray(40, 'u'));
	writeFile(one.path() % "/z" % precomposed, QByteArray(40, 'u'));

	if (compareFolders(several.path(), one.path()).differences.size() != 3)
	{
		WARN("The three names are not distinct on this filesystem, or were normalized on create");
		return;
	}

	{
		// Several on the left: the first in path order gets the counterpart
		const auto result = compareFolders(several.path(), one.path(), PairingMode::FoldCaseAndNormalization);

		CHECK(result.identicalFiles == 1);
		REQUIRE(result.differences.size() == 1);
		CHECK(result.differences.front().relativePath == second);
		CHECK(result.differences.front().status == EntryDifference::OnlyInLeft);
	}

	{
		// Several on the right: none is preferred over the other
		const auto result = compareFolders(one.path(), several.path(), PairingMode::FoldCaseAndNormalization);

		CHECK(result.identicalFiles == 0);
		CHECK(result.differences.size() == 3);
	}
}

TEST_CASE("compareFolders: progress rises to completion", "[foldercomparison]")
{
	QTemporaryDir left, right;
	REQUIRE(left.isValid());
	REQUIRE(right.isValid());

	const auto populate = [](const QString& root) {
		writeFile(root % "/first.bin", QByteArray(4000, 'a'));
		writeFile(root % "/second.bin", QByteArray(4000, 'b'));
	};

	populate(left.path());
	populate(right.path());

	int lastPercent = -1;
	bool monotonic = true;
	const auto result = compareFolders(left.path(), right.path(), PairingMode::Exact, std::atomic<bool>{ false }, [&](int percent) {
		monotonic = monotonic && percent >= lastPercent;
		lastPercent = percent;
	});

	CHECK(result.identicalFiles == 2);
	CHECK(monotonic);
	CHECK(lastPercent == 100);
}

TEST_CASE("compareFolders: an aborted comparison says so", "[foldercomparison]")
{
	QTemporaryDir left, right;
	REQUIRE(left.isValid());
	REQUIRE(right.isValid());

	writeFile(left.path() % "/a.bin", QByteArray(100, 'a'));
	writeFile(right.path() % "/a.bin", QByteArray(100, 'a'));

	const std::atomic<bool> abort{ true };
	const auto result = compareFolders(left.path(), right.path(), PairingMode::Exact, abort);

	CHECK(result.aborted);
	CHECK(result.identicalFiles == 0);
}
