#include "foldercomparison/filecontentcomparison.h"
#include "crandomdatagenerator.h"
#ifdef _WIN32
#include "link_helpers.hpp"
#include "stream_helpers.hpp"
#endif


// Submodule includes
#include "3rdparty/catch2/catch_runner.h"
#include "compiler/compiler_warnings_control.h"
#include "file.hpp" // thin_io
#include "qt_paths.hpp" // thin_io
#include "qtcore_helpers/qstring_helpers.hpp"
#include "timing/ctimeelapsed.h"


DISABLE_COMPILER_WARNINGS
#include "qtcore_helpers/catch_qt.hpp" // qtutils

#include <QDir>
#include <QFile>
#include <QStringList>
#include <QTemporaryDir>
RESTORE_COMPILER_WARNINGS

#include <atomic>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <stdint.h>
#include <vector>

static uint32_t g_randomSeed = 0; // std::random seed

TEST_CASE("compareFileContents: random files compared with copies of themselves are equal", "[filecontentcomparison][randomdata]")
{
	QTemporaryDir sourceDirectory;
	if (!sourceDirectory.isValid())
	{
		FAIL();
		return;
	}

	CRandomDataGenerator gen;
	gen.setSeed(g_randomSeed);
	QFile fileA(sourceDirectory.filePath(QSL("A"))), fileB(sourceDirectory.filePath(QSL("B")));
	CTimeElapsed timer(true);
	timer.pause();
	for (int i = 0; i < 500; ++i)
	{
		const int length = gen.randomNumber<int>(10, 3 * 1024 * 1024);
		const auto data = gen.randomString(length).toLatin1();
		if (!fileA.open(QFile::WriteOnly) || !fileB.open(QFile::WriteOnly))
		{
			FAIL();
			return;
		}

		if (fileA.write(data) != data.size() || fileB.write(data) != data.size())
		{
			FAIL();
			return;
		}

		fileA.close();
		fileB.close();

		timer.resume();
		CHECK(compareFileContents(fileA.fileName(), fileB.fileName()) == ContentComparisonResult::Equal);
		timer.pause();
	}

	std::cout << "Total time taken to process 500 randomly sized files: " << (float)timer.elapsed() / 1000.0f;
}

TEST_CASE("compareFileContents: random files differ from other random files and from copies with one byte changed", "[filecontentcomparison][randomdata]")
{
	QTemporaryDir sourceDirectory;
	CRandomDataGenerator gen;
	gen.setSeed(g_randomSeed);
	QFile fileA{sourceDirectory.filePath(QSL("A"))}, fileB{sourceDirectory.filePath(QSL("B"))};

	SECTION("Completely random data")
	{
		for (int i = 0; i < 500; ++i)
		{
			const int length = gen.randomNumber<int>(10, 3 * 1024 * 1024);
			if (!fileA.open(QFile::ReadWrite) || !fileB.open(QFile::ReadWrite))
			{
				FAIL();
				return;
			}

			const auto dataA = gen.randomString(length).toLatin1();
			const auto dataB = gen.randomString(length).toLatin1();
			if (fileA.write(dataA) != length || fileB.write(dataB) != length)
			{
				FAIL();
				return;
			}

			fileA.close();
			fileB.close();

			CHECK(compareFileContents(fileA.fileName(), fileB.fileName()) == ContentComparisonResult::Different);
		}
	}

	SECTION("Data differing in just one byte")
	{
		for (int i = 0; i < 500; ++i)
		{
			const int length = gen.randomNumber<int>(10, 3 * 1024 * 1024);
			if (!fileA.open(QFile::ReadWrite) || !fileB.open(QFile::ReadWrite))
			{
				FAIL();
				return;
			}

			const QByteArray dataA = gen.randomString(length).toLatin1();
			QByteArray dataB = dataA;
			dataB[dataB.size() - 1] = static_cast<char>(~(int)dataB[dataB.size() - 1]);
			if (fileA.write(dataA) != length || fileB.write(dataB) != length)
			{
				FAIL();
				return;
			}

			fileA.close();
			fileB.close();

			CHECK(compareFileContents(fileA.fileName(), fileB.fileName()) == ContentComparisonResult::Different);
		}
	}
}

namespace {

// compareFileContents() compares files in blocks of this size
constexpr qsizetype comparisonBlockSize = 8 * 1024 * 1024;

// Distinct byte values, so a shifted or misread block cannot pass for the expected one
[[nodiscard]] QByteArray patternedData(const qsizetype size)
{
	QByteArray data(size, Qt::Uninitialized);
	char* const bytes = data.data();
	for (qsizetype i = 0; i < size; ++i)
		bytes[i] = static_cast<char>((i * 31 + 7) % 251);
	return data;
}

QString writePath(const QString& path, const QByteArray& contents)
{
	QFile file{ path };
	REQUIRE(file.open(QFile::WriteOnly));
	REQUIRE(file.write(contents) == contents.size());
	return path;
}

QString writeFile(const QTemporaryDir& dir, const QString& name, const QByteArray& contents)
{
	return writePath(dir.filePath(name), contents);
}

#ifdef _WIN32
// Not through QTemporaryDir::filePath(): it takes "a:name" for a path on drive A
QString writeStream(const QString& filePath, const QString& name, const QByteArray& contents)
{
	return writePath(filePath + QLatin1Char(':') + name, contents);
}
#endif

[[nodiscard]] QByteArray withByteFlipped(QByteArray data, const qsizetype index)
{
	data[index] = static_cast<char>(~data[index]);
	return data;
}

} // namespace

TEST_CASE("compareFileContents: two empty files are equal with no progress reported", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QString a = writeFile(dir, QSL("a"), {}), b = writeFile(dir, QSL("b"), {});

	int progressReports = 0;
	CHECK(compareFileContents(a, b, std::atomic<bool>{ false }, [&progressReports](uint64_t) { ++progressReports; }) == ContentComparisonResult::Equal);
	CHECK(progressReports == 0);
}

TEST_CASE("compareFileContents: files of different sizes differ; an empty one included", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QString empty = writeFile(dir, QSL("empty"), {});
	const QString shorter = writeFile(dir, QSL("shorter"), patternedData(100));
	const QString longer = writeFile(dir, QSL("longer"), patternedData(101)); // Starts with the same 100 bytes

	CHECK(compareFileContents(empty, shorter) == ContentComparisonResult::Different);
	CHECK(compareFileContents(shorter, empty) == ContentComparisonResult::Different);
	CHECK(compareFileContents(shorter, longer) == ContentComparisonResult::Different);
	CHECK(compareFileContents(longer, shorter) == ContentComparisonResult::Different);
}

TEST_CASE("compareFileContents: files of the same size differ by a single byte anywhere including either side of a block boundary", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const qsizetype size = 2 * comparisonBlockSize + 1; // Three blocks, the last one a single byte
	const QByteArray data = patternedData(size);
	const QString a = writeFile(dir, QSL("a"), data);

	qsizetype index = 0;
	SECTION("The first byte") { index = 0; }
	SECTION("The last byte of the first block") { index = comparisonBlockSize - 1; }
	SECTION("The first byte of the second block") { index = comparisonBlockSize; }
	SECTION("The only byte of the last block") { index = size - 1; }

	CAPTURE(index);
	const QString b = writeFile(dir, QSL("b"), withByteFlipped(data, index));
	CHECK(compareFileContents(a, b) == ContentComparisonResult::Different);
	CHECK(compareFileContents(b, a) == ContentComparisonResult::Different);
}

TEST_CASE("compareFileContents: equal files of several blocks are equal with the progress adding up to their size a block at a time", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());

	qsizetype size = 0;
	SECTION("One byte") { size = 1; }
	SECTION("Exactly one block") { size = comparisonBlockSize; }
	SECTION("A block and a byte") { size = comparisonBlockSize + 1; }
	SECTION("Several blocks and a partial one") { size = 3 * comparisonBlockSize + 12345; }

	CAPTURE(size);
	const QByteArray data = patternedData(size);
	const QString a = writeFile(dir, QSL("a"), data), b = writeFile(dir, QSL("b"), data);

	uint64_t reportedBytes = 0;
	bool everyReportWithinABlock = true;
	CHECK(compareFileContents(a, b, std::atomic<bool>{ false }, [&](const uint64_t bytesCompared) {
		reportedBytes += bytesCompared;
		everyReportWithinABlock &= bytesCompared > 0 && bytesCompared <= static_cast<uint64_t>(comparisonBlockSize);
	}) == ContentComparisonResult::Equal);
	CHECK(reportedBytes == static_cast<uint64_t>(size));
	CHECK(everyReportWithinABlock);
}

TEST_CASE("compareFileContents: a file is equal to itself", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QString a = writeFile(dir, QSL("a"), patternedData(comparisonBlockSize + 1));

	CHECK(compareFileContents(a, a) == ContentComparisonResult::Equal);
}

TEST_CASE("compareFileContents: a file that does not exist or a folder is an error on either side", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QString file = writeFile(dir, QSL("file"), patternedData(10));
	const QString emptyFile = writeFile(dir, QSL("empty"), {});
	const QString missing = dir.filePath(QSL("missing"));
	REQUIRE(QDir{ dir.path() }.mkdir(QSL("folder")));
	const QString folder = dir.filePath(QSL("folder"));

	for (const QString& unreadable : { missing, folder })
	{
		CAPTURE(unreadable);
		CHECK(compareFileContents(file, unreadable) == ContentComparisonResult::Error);
		CHECK(compareFileContents(unreadable, file) == ContentComparisonResult::Error);
		// Not merely the size check: an empty file has the size a missing one would report
		CHECK(compareFileContents(emptyFile, unreadable) == ContentComparisonResult::Error);
		CHECK(compareFileContents(unreadable, unreadable) == ContentComparisonResult::Error);
	}
}

TEST_CASE("compareFileContents: an abort stops before the next block; the comparison reports it rather than a result", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QByteArray data = patternedData(2 * comparisonBlockSize + 1);
	const QString a = writeFile(dir, QSL("a"), data);
	// Differs only in the last block, which an abort after the first block never reaches
	const QString b = writeFile(dir, QSL("b"), withByteFlipped(data, data.size() - 1));

	SECTION("Requested before the comparison starts")
	{
		int progressReports = 0;
		CHECK(compareFileContents(a, a, std::atomic<bool>{ true }, [&progressReports](uint64_t) { ++progressReports; }) == ContentComparisonResult::Aborted);
		CHECK(progressReports == 0);
	}

	SECTION("Requested once the first block is compared")
	{
		std::atomic<bool> abort = false;
		int progressReports = 0;
		CHECK(compareFileContents(a, b, abort, [&](uint64_t) {
			++progressReports;
			abort = true;
		}) == ContentComparisonResult::Aborted);
		CHECK(progressReports == 1);
	}
}

TEST_CASE("CFileContentComparer: one comparer gives each of several pairs its own result", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QByteArray large = patternedData(comparisonBlockSize + 1), small = patternedData(5000);
	const QString largeA = writeFile(dir, QSL("largeA"), large), largeB = writeFile(dir, QSL("largeB"), large);
	// Past the end of the small files, whose comparison must not read what this one leaves there
	const QString largeDifferent = writeFile(dir, QSL("largeDifferent"), withByteFlipped(large, small.size() + 1000));
	const QString smallA = writeFile(dir, QSL("smallA"), small), smallB = writeFile(dir, QSL("smallB"), small);
	const QString smallDifferent = writeFile(dir, QSL("smallDifferent"), withByteFlipped(small, small.size() - 1));

	CFileContentComparer comparer;
	CHECK(comparer.compare(largeA, largeB) == ContentComparisonResult::Equal);
	CHECK(comparer.compare(largeA, largeDifferent) == ContentComparisonResult::Different);
	CHECK(comparer.compare(smallA, smallB) == ContentComparisonResult::Equal);
	CHECK(comparer.compare(smallA, smallDifferent) == ContentComparisonResult::Different);
	CHECK(comparer.compare(smallA, dir.filePath(QSL("missing"))) == ContentComparisonResult::Error);
	CHECK(comparer.compare(largeA, largeB) == ContentComparisonResult::Equal);
}

TEST_CASE("CFileContentComparer: one file compared with several others gives each its own result", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QByteArray data = patternedData(2 * comparisonBlockSize + 1);
	const QString reference = writeFile(dir, QSL("reference"), data);
	// The files that drop out early surround the equal ones
	const QStringList others{
		writeFile(dir, QSL("firstByte"), withByteFlipped(data, 0)),
		writeFile(dir, QSL("equal"), data),
		writeFile(dir, QSL("shorter"), data.first(data.size() - 1)),
		dir.filePath(QSL("missing")),
		writeFile(dir, QSL("secondBlock"), withByteFlipped(data, comparisonBlockSize)),
		writeFile(dir, QSL("equalToo"), data),
		writeFile(dir, QSL("lastByte"), withByteFlipped(data, data.size() - 1))
	};

	uint64_t reportedBytes = 0;
	CFileContentComparer comparer;
	const auto results = comparer.compareContentsWithEach(reference, others, std::atomic<bool>{ false }, [&reportedBytes](const uint64_t bytes) { reportedBytes += bytes; });

	using enum ContentComparisonResult;
	REQUIRE(results.has_value());
	CHECK(*results == std::vector{ Different, Equal, Different, Error, Different, Equal, Different });
	// The blocks found equal: all of two files, one of secondBlock, two of lastByte
	CHECK(reportedBytes == static_cast<uint64_t>(2 * data.size() + 3 * comparisonBlockSize));
}

TEST_CASE("CFileContentComparer: a file compared with several others that cannot be read gives no results", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QStringList others{ writeFile(dir, QSL("a"), {}), dir.filePath(QSL("missing too")) };

	CHECK_FALSE(CFileContentComparer{}.compareContentsWithEach(dir.filePath(QSL("missing")), others).has_value());
}

TEST_CASE("CFileContentComparer: an abort keeps the results already certain when comparing one file with several", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QByteArray data = patternedData(comparisonBlockSize + 1);
	const QString reference = writeFile(dir, QSL("reference"), data);
	const QStringList others{ writeFile(dir, QSL("different"), withByteFlipped(data, 0)), writeFile(dir, QSL("a"), data), writeFile(dir, QSL("b"), data) };

	std::atomic<bool> abort = false;
	const auto results = CFileContentComparer{}.compareContentsWithEach(reference, others, abort, [&abort](uint64_t) { abort = true; });

	using enum ContentComparisonResult;
	REQUIRE(results.has_value());
	CHECK(*results == std::vector{ Different, Aborted, Aborted });
}

TEST_CASE("CFileContentComparer: one file compared with more files than it opens at once", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QByteArray data = patternedData(100);
	const QString reference = writeFile(dir, QSL("reference"), data);
	QStringList others;
	std::vector<ContentComparisonResult> expected;
	for (int i = 0; i < 70; ++i)
	{
		const bool equal = i % 3 != 0;
		others.push_back(writeFile(dir, QString::number(i), equal ? data : withByteFlipped(data, i)));
		expected.push_back(equal ? ContentComparisonResult::Equal : ContentComparisonResult::Different);
	}

	CHECK(CFileContentComparer{}.compareContentsWithEach(reference, others) == expected);
}

TEST_CASE("CFileContentComparer: a file that shrinks while one file is compared with several", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QByteArray data = patternedData(comparisonBlockSize + 1);
	const QString reference = writeFile(dir, QSL("reference"), data);
	const QStringList others{ writeFile(dir, QSL("a"), data), writeFile(dir, QSL("b"), data) };

	QString shrinking;
	std::optional<std::vector<ContentComparisonResult>> expected;
	SECTION("The reference") { shrinking = reference; }
	SECTION("One of the others")
	{
		shrinking = others[0];
		expected = std::vector{ ContentComparisonResult::Error, ContentComparisonResult::Equal };
	}

	bool resized = false;
	const auto results = CFileContentComparer{}.compareContentsWithEach(reference, others, std::atomic<bool>{ false }, [&](uint64_t) {
		if (!resized)
			resized = QFile{ shrinking }.resize(comparisonBlockSize);
	});
	CHECK(resized);
	CHECK(results == expected);
}

TEST_CASE("compareFileContents: a file resized during the comparison", "[filecontentcomparison]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QByteArray data = patternedData(2 * comparisonBlockSize + 1);
	const QString a = writeFile(dir, QSL("a"), data), b = writeFile(dir, QSL("b"), data);

	qint64 newSize = 0;
	ContentComparisonResult expected = ContentComparisonResult::Error;
	SECTION("Shrunk below the next block") { newSize = comparisonBlockSize; }
	SECTION("Shrunk inside the next block") { newSize = comparisonBlockSize + 1000; }
	SECTION("Grown: nothing past the size at the start is compared")
	{
		newSize = data.size() + 5000;
		expected = ContentComparisonResult::Equal;
	}

	CAPTURE(newSize);
	bool resized = false;
	const auto resizeOnce = [&](uint64_t) {
		if (!resized)
			resized = QFile{ b }.resize(newSize);
	};
	CHECK(compareFileContents(a, b, std::atomic<bool>{ false }, resizeOnce) == expected);
	CHECK(resized);
}

#ifdef _WIN32

TEST_CASE("compareFileContents: files with equal contents differ in their alternate data streams", "[filecontentcomparison][streams]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QByteArray data = patternedData(100);
	const QString a = writeFile(dir, QSL("a"), data), b = writeFile(dir, QSL("b"), data);
	if (!volumeHasAlternateStreams(a))
	{
		WARN("The test filesystem has no alternate data streams");
		return;
	}

	const QByteArray stream = patternedData(comparisonBlockSize + 1); // Two blocks, the second one a single byte
	ContentComparisonResult expected = ContentComparisonResult::StreamsDiffer;

	SECTION("The same streams, added in another order")
	{
		writeStream(a, QSL("first"), stream);
		writeStream(a, QSL("second"), QByteArray{ "second" });
		writeStream(a, QSL("empty"), {});
		writeStream(b, QSL("empty"), {});
		writeStream(b, QSL("second"), QByteArray{ "second" });
		writeStream(b, QSL("first"), stream);
		expected = ContentComparisonResult::Equal;
	}

	SECTION("The same name in another letter case")
	{
		writeStream(a, QSL("Zone.Identifier"), QByteArray{ "zone" });
		writeStream(b, QSL("zone.identifier"), QByteArray{ "zone" });
		expected = ContentComparisonResult::Equal;
	}

	SECTION("A stream on one side only") { writeStream(a, QSL("stream"), QByteArray{ "stream" }); }
	SECTION("An empty stream on one side only") { writeStream(a, QSL("stream"), {}); }

	SECTION("More streams on one side")
	{
		writeStream(a, QSL("first"), QByteArray{ "stream" });
		writeStream(a, QSL("second"), QByteArray{ "stream" });
		writeStream(b, QSL("first"), QByteArray{ "stream" });
	}

	SECTION("Another name")
	{
		writeStream(a, QSL("first"), QByteArray{ "stream" });
		writeStream(b, QSL("second"), QByteArray{ "stream" });
	}

	SECTION("Another size")
	{
		writeStream(a, QSL("stream"), QByteArray{ "stream" });
		writeStream(b, QSL("stream"), QByteArray{ "streams" });
	}

	SECTION("Another last byte")
	{
		writeStream(a, QSL("stream"), stream);
		writeStream(b, QSL("stream"), withByteFlipped(stream, stream.size() - 1));
	}

	SECTION("The second of two streams")
	{
		writeStream(a, QSL("first"), QByteArray{ "stream" });
		writeStream(b, QSL("first"), QByteArray{ "stream" });
		writeStream(a, QSL("second"), QByteArray{ "stream" });
		writeStream(b, QSL("second"), QByteArray{ "Stream" });
	}

	SECTION("Different contents come before different streams")
	{
		writeStream(a, QSL("stream"), QByteArray{ "stream" });
		writeFile(dir, QSL("b"), withByteFlipped(data, 0));
		expected = ContentComparisonResult::Different;
	}

	uint64_t reportedBytes = 0;
	CHECK(compareFileContents(a, b, std::atomic<bool>{ false }, [&](const uint64_t bytesCompared) { reportedBytes += bytesCompared; }) == expected);
	CHECK(compareFileContents(b, a) == expected);
	// The contents only
	CHECK(reportedBytes == (expected == ContentComparisonResult::Different ? 0 : static_cast<uint64_t>(data.size())));
}

TEST_CASE("compareFileContents: the streams of empty files are compared", "[filecontentcomparison][streams]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QString a = writeFile(dir, QSL("a"), {}), b = writeFile(dir, QSL("b"), {});
	if (!volumeHasAlternateStreams(a))
	{
		WARN("The test filesystem has no alternate data streams");
		return;
	}

	writeStream(a, QSL("stream"), QByteArray{ "stream" });
	CHECK(compareFileContents(a, b) == ContentComparisonResult::StreamsDiffer);
	CHECK(CFileContentComparer{}.compareContentsWithEach(a, QStringList{ b }) == std::vector{ ContentComparisonResult::Equal }); // Contents only
	writeStream(b, QSL("stream"), QByteArray{ "stream" });
	CHECK(compareFileContents(a, b) == ContentComparisonResult::Equal);
}

TEST_CASE("compareFileContents: an abort stops the comparison of the streams", "[filecontentcomparison][streams]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QByteArray data = patternedData(100);
	const QString a = writeFile(dir, QSL("a"), data), b = writeFile(dir, QSL("b"), data);
	if (!volumeHasAlternateStreams(a))
	{
		WARN("The test filesystem has no alternate data streams");
		return;
	}
	writeStream(a, QSL("stream"), QByteArray{ "stream" });
	writeStream(b, QSL("stream"), QByteArray{ "Stream" });

	std::atomic<bool> abort = false;
	CHECK(compareFileContents(a, b, abort, [&abort](uint64_t) { abort = true; }) == ContentComparisonResult::Aborted);
}

TEST_CASE("compareFileContents: a stream that cannot be read is an error", "[filecontentcomparison][streams]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QString a = writeFile(dir, QSL("a"), patternedData(100)), b = writeFile(dir, QSL("b"), patternedData(100));
	if (!volumeHasAlternateStreams(a))
	{
		WARN("The test filesystem has no alternate data streams");
		return;
	}
	writeStream(a, QSL("stream"), QByteArray{ "stream" });
	const QString streamB = writeStream(b, QSL("stream"), QByteArray{ "stream" });

	thin_io::file exclusive;
	REQUIRE(exclusive.open(thin_io::native_path(streamB).data(), thin_io::file::access_mode::Read, thin_io::file::sys_cache_mode::CachingEnabled,
		thin_io::file::sharing_mode::NoSharing));
	CHECK(compareFileContents(a, b) == ContentComparisonResult::Error);
	CHECK(compareFileContents(b, a) == ContentComparisonResult::Error);
	REQUIRE(exclusive.close());
	CHECK(compareFileContents(a, b) == ContentComparisonResult::Equal);
}

TEST_CASE("compareFileContents: files reached through links are compared with their targets' streams", "[filecontentcomparison][streams]")
{
	const QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const QByteArray data = patternedData(100);
	REQUIRE(QDir{ dir.path() }.mkdir(QSL("target")));
	const QString a = writeFile(dir, QSL("target/a"), data), b = writeFile(dir, QSL("b"), data);
	if (!volumeHasAlternateStreams(a))
	{
		WARN("The test filesystem has no alternate data streams");
		return;
	}
	writeStream(a, QSL("stream"), QByteArray{ "stream" });
	writeStream(b, QSL("stream"), QByteArray{ "stream" });

	QString linked;
	SECTION("Through a folder junction")
	{
		REQUIRE(createDirectoryLink(dir.filePath(QSL("target")), dir.filePath(QSL("junction"))));
		linked = dir.filePath(QSL("junction/a"));
	}
	SECTION("Through a file symbolic link")
	{
		linked = dir.filePath(QSL("link"));
		if (!createFileSymlink(a, linked))
		{
			REQUIRE_FALSE(qEnvironmentVariableIsSet("FILE_OPERATIONS_TEST_SYMLINKS"));
			WARN("Symbolic links cannot be created: test skipped");
			return;
		}
	}

	CHECK(compareFileContents(linked, b) == ContentComparisonResult::Equal);
	writeStream(b, QSL("stream"), QByteArray{ "Stream" });
	CHECK(compareFileContents(linked, b) == ContentComparisonResult::StreamsDiffer);
}

TEST_CASE("compareFileContents: streams count only where both volumes have them", "[filecontentcomparison][streams]")
{
	static constexpr const char* secondVolumeVariable = "FILE_OPERATIONS_TEST_SECOND_VOLUME";
	if (!qEnvironmentVariableIsSet(secondVolumeVariable))
	{
		WARN("FILE_OPERATIONS_TEST_SECOND_VOLUME is unset: comparison across volumes skipped");
		return;
	}

	const QTemporaryDir dir, otherDir{ qEnvironmentVariable(secondVolumeVariable) + QSL("/comparison-XXXXXX") };
	REQUIRE(dir.isValid());
	REQUIRE(otherDir.isValid());
	const QString a = writeFile(dir, QSL("a"), patternedData(100)), b = writeFile(otherDir, QSL("b"), patternedData(100));
	const bool firstHasStreams = volumeHasAlternateStreams(a), secondHasStreams = volumeHasAlternateStreams(b);

	if (firstHasStreams)
		writeStream(a, QSL("stream"), QByteArray{ "stream" });
	else if (secondHasStreams)
		writeStream(b, QSL("stream"), QByteArray{ "stream" });

	const auto expected = firstHasStreams && secondHasStreams ? ContentComparisonResult::StreamsDiffer : ContentComparisonResult::Equal;
	CHECK(compareFileContents(a, b) == expected);
	CHECK(compareFileContents(b, a) == expected);
}

#endif

int main(int argc, char* argv[])
{
	return runCatchSession(argc, argv, { .randomSeed = &g_randomSeed });
}
