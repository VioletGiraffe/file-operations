// WP2: the staged file copy lifecycle - exclusive staging, chunked transfer, required metadata,
// durability policy, atomic publication, and cleanup, with exact FailedAction attribution.

#include "fileoperations/cstagedfilecopy.h"
#include "fileoperations/operationtesthooks.h"

#include "fileoperationtesthelpers.h"
#ifdef _WIN32
#include "stream_helpers.hpp"
#endif


// Submodule includes
#include "compiler/compiler_warnings_control.h"
#ifndef _WIN32
#include "threading/cinterruptablethread.h"
#endif


DISABLE_COMPILER_WARNINGS
#include <QStorageInfo>
#include <QStringBuilder>
#include <QTemporaryDir>
#include <QUuid>
RESTORE_COMPILER_WARNINGS

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <thread>
#endif

#include <stdexcept>

using OperationTestHooks::CFaultHookScope;
using OperationTestHooks::Point;

namespace
{

#ifdef _WIN32
constexpr NativeErrorCode accessDeniedCode = ERROR_ACCESS_DENIED;
constexpr NativeErrorCode ioFailureCode = ERROR_GEN_FAILURE;
constexpr NativeErrorCode diskFullCode = ERROR_DISK_FULL;
constexpr NativeErrorCode alreadyExistsCode = ERROR_FILE_EXISTS;
constexpr NativeErrorCode unsupportedCode = ERROR_INVALID_FUNCTION;
constexpr NativeErrorCode invalidArgumentCode = ERROR_INVALID_PARAMETER;
#else
constexpr NativeErrorCode accessDeniedCode = EACCES;
constexpr NativeErrorCode ioFailureCode = EIO;
constexpr NativeErrorCode diskFullCode = ENOSPC;
constexpr NativeErrorCode alreadyExistsCode = EEXIST;
constexpr NativeErrorCode unsupportedCode = ENOSYS;
constexpr NativeErrorCode invalidArgumentCode = EINVAL;
#endif

bool proceed(uint64_t /*bytesCopied*/)
{
	return true;
}

std::expected<CStagedFileCopy::TransferResult, FailureDetails> transfer(CStagedFileCopy& session, const CStagedFileCopy::ProgressCallback& onProgress = proceed,
	const uint64_t chunkSize = 64 * 1024)
{
	CTransferBuffer buffer{ chunkSize };
	return session.transfer(buffer, onProgress);
}

void stageAll(CStagedFileCopy& session)
{
	REQUIRE(transfer(session) == CStagedFileCopy::TransferResult::Transferred);
}

// A complete session over an already-validated begin; returns commit()'s result.
std::expected<void, FailureDetails> copyFile(const QString& source, const QString& destination,
	const ReplacementMode replacement = ReplacementMode::RequireAbsent,
	const CommitDurability durability = CommitDurability::NoFlush)
{
	auto session = CStagedFileCopy::begin(ep(source), ep(destination));
	REQUIRE(session.has_value());
	stageAll(*session);
	return session->commit(replacement, durability);
}

void removeLeftoverStagingFiles(const QString& directory)
{
	for (const QString& leftover : QDir{ directory }.entryList({ QStringLiteral(".file-commander-copy-*") }, QDir::Files | QDir::Hidden | QDir::System))
		QFile::remove(directory % '/' % leftover);
}

#ifdef _WIN32
DWORD entryAttributes(const QString& path)
{
	const DWORD attributes = ::GetFileAttributesW(path.toStdWString().c_str());
	REQUIRE(attributes != INVALID_FILE_ATTRIBUTES);
	return attributes;
}

void setEntryAttributes(const QString& path, const DWORD attributes)
{
	REQUIRE(::SetFileAttributesW(path.toStdWString().c_str(), attributes) != 0);
}
#else
uint32_t entryPermissionMode(const QString& path)
{
	struct stat entryStat;
	REQUIRE(::stat(QFile::encodeName(path).constData(), &entryStat) == 0);
	return static_cast<uint32_t>(entryStat.st_mode) & 07777u;
}
#endif

} // namespace

//
// The successful lifecycle
//

TEST_CASE("staged copy: empty / one-chunk / multi-chunk files", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	SECTION("empty file")
	{
		writeTestFile(base % "/empty.bin", {});
		REQUIRE(copyFile(base % "/empty.bin", base % "/empty-copy.bin").has_value());
		CHECK(readFileContents(base % "/empty-copy.bin").isEmpty());
		CHECK(snapshotOf(base % "/empty-copy.bin").kind == OperationEntryKind::RegularFile);
	}

	SECTION("one chunk")
	{
		const QByteArray contents = patternedContents(3000);
		writeTestFile(base % "/small.bin", contents);
		REQUIRE(copyFile(base % "/small.bin", base % "/small-copy.bin").has_value());
		CHECK(readFileContents(base % "/small-copy.bin") == contents);
	}

	SECTION("multiple chunks, either side of the uncached write threshold and of a sector boundary")
	{
		const int size = GENERATE(300'000, 512 * 1024 - 1, 512 * 1024, 512 * 1024 + 1, 3 * 1024 * 1024, 3 * 1024 * 1024 + 4097);
		CAPTURE(size);
		const QByteArray contents = patternedContents(size);
		writeTestFile(base % "/large.bin", contents);

		auto session = CStagedFileCopy::begin(ep(base % "/large.bin"), ep(base % "/large-copy.bin"));
		REQUIRE(session.has_value());
		uint64_t copied = 0;
		int calls = 0;
		REQUIRE(transfer(*session, [&](const uint64_t bytesCopied) {
			if (calls++ == 0)
				CHECK(bytesCopied == 0);
			copied += bytesCopied;
			return true;
		}) == CStagedFileCopy::TransferResult::Transferred);
		CHECK(copied == static_cast<uint64_t>(size));
		REQUIRE(session->commit(ReplacementMode::RequireAbsent, CommitDurability::NoFlush).has_value());
		CHECK(readFileContents(base % "/large-copy.bin") == contents);
	}

	CHECK(stagingFileCount(base) == 0);
}

TEST_CASE("staged copy: the destination entry appears only at publication", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	writeTestFile(base % "/source.bin", patternedContents(200'000));

	auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
	REQUIRE(session.has_value());
	CHECK(stagingFileCount(base) == 0);

	REQUIRE(transfer(*session, [&](uint64_t) {
		CHECK(stagingFileCount(base) == 1);
		CHECK(entryAbsent(base % "/dest.bin"));
		return true;
	}) == CStagedFileCopy::TransferResult::Transferred);
	CHECK(entryAbsent(base % "/dest.bin")); // Fully staged, still unpublished

	REQUIRE(session->commit(ReplacementMode::RequireAbsent, CommitDurability::NoFlush).has_value());
	CHECK(snapshotOf(base % "/dest.bin").kind == OperationEntryKind::RegularFile);
	CHECK(stagingFileCount(base) == 0);
}

#ifndef _WIN32 // CopyFileEx keeps other programs from writing the source
TEST_CASE("staged copy: the source size is fixed at begin", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray contents = patternedContents(10'000);
	writeTestFile(base % "/source.bin", contents);

	auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
	REQUIRE(session.has_value());

	bool resized = false;
	const auto resizeAfterFirstChunk = [&](const qint64 newSize) {
		return [&resized, &base, newSize](const uint64_t bytesCopied) {
			if (bytesCopied != 0 && !resized)
			{
				REQUIRE(QFile{ base % "/source.bin" }.resize(newSize));
				resized = true;
			}
			return true;
		};
	};

	SECTION("a source that grows afterwards contributes nothing past the captured size")
	{
		REQUIRE(transfer(*session, resizeAfterFirstChunk(15'000), 4096) == CStagedFileCopy::TransferResult::Transferred);
		REQUIRE(session->commit(ReplacementMode::RequireAbsent, CommitDurability::NoFlush).has_value());
		CHECK(readFileContents(base % "/dest.bin") == contents);
	}

	SECTION("a source truncated afterwards fails the first chunk that falls off the end")
	{
		const int newSize = GENERATE(2000, 4096 + 1000); // Below the copied chunk, and inside the next one
		CAPTURE(newSize);
		const auto transferred = transfer(*session, resizeAfterFirstChunk(newSize), 4096);
		REQUIRE(!transferred.has_value());
		CHECK(transferred.error().action == FailedAction::ReadSource);

		REQUIRE(session->abort().has_value());
		CHECK(entryAbsent(base % "/dest.bin"));
	}

	CHECK(resized);
	CHECK(stagingFileCount(base) == 0);
}
#endif

TEST_CASE("staged copy: unique staging creation retries on a name collision", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	writeTestFile(base % "/source.bin", patternedContents(1000));

	CFaultHookScope scope;
	scope.forceNativeError(Point::StagedCopy_CreateStaging_Native, alreadyExistsCode);

	REQUIRE(copyFile(base % "/source.bin", base % "/dest.bin").has_value());
	CHECK(scope.forcedErrorConsumed(Point::StagedCopy_CreateStaging_Native));
	CHECK(scope.arrivalCount(Point::StagedCopy_CreateStaging_Native) == 2); // The collision, then the successful retry
	CHECK(stagingFileCount(base) == 0);
}

//
// Failure exits and old-destination preservation
//

TEST_CASE("staged copy: the old destination is preserved through every pre-publication failure", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray oldContents{ "OLD DESTINATION" };
	writeTestFile(base % "/dest.bin", oldContents);
	writeTestFile(base % "/source.bin", patternedContents(10'000));

	SECTION("staging creation failure")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_CreateStaging_Native, accessDeniedCode);

		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		const auto transferred = transfer(*session);
		REQUIRE(!transferred.has_value());
		CHECK(transferred.error().action == FailedAction::PrepareStagingFile);
		CHECK(transferred.error().filesystemError.category == FileErrorCategory::PermissionDenied);
		CHECK(transferred.error().filesystemError.nativeCode == accessDeniedCode);
		REQUIRE(session->abort().has_value());
	}

#ifndef _WIN32
	SECTION("resize failure")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_ResizeStaging_Native, diskFullCode);

		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		const auto transferred = transfer(*session);
		REQUIRE(!transferred.has_value());
		CHECK(transferred.error().action == FailedAction::PrepareStagingFile);
		CHECK(transferred.error().filesystemError.category == FileErrorCategory::NotEnoughSpace);
		REQUIRE(session->abort().has_value());
	}
#endif

	SECTION("write failure")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_WriteStaging_Native, ioFailureCode);

		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		const auto transferred = transfer(*session);
		REQUIRE(!transferred.has_value());
		CHECK(transferred.error().action == FailedAction::WriteDestination);
		CHECK(transferred.error().filesystemError.category == FileErrorCategory::IoFailure);
		REQUIRE(session->abort().has_value());
	}

	SECTION("flush failure")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_FlushStaging_Native, ioFailureCode);

		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		stageAll(*session);
		const auto committed = session->commit(ReplacementMode::ReplaceExistingFile, CommitDurability::FlushBeforePublish);
		REQUIRE(!committed.has_value());
		CHECK(committed.error().action == FailedAction::WriteDestination);
		REQUIRE(session->abort().has_value());
	}

	SECTION("metadata application failure")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_ApplyMetadata_Native, accessDeniedCode);

		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		stageAll(*session);
		const auto committed = session->commit(ReplacementMode::ReplaceExistingFile, CommitDurability::NoFlush);
		REQUIRE(!committed.has_value());
		CHECK(committed.error().action == FailedAction::PreserveFileMetadata);
		CHECK(committed.error().filesystemError.category == FileErrorCategory::PermissionDenied);
		REQUIRE(session->abort().has_value());
	}

#ifndef _WIN32
	SECTION("pre-publication close failure")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_CloseStaging_Native, ioFailureCode);

		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		stageAll(*session);
		const auto committed = session->commit(ReplacementMode::ReplaceExistingFile, CommitDurability::NoFlush);
		REQUIRE(!committed.has_value());
		CHECK(committed.error().action == FailedAction::WriteDestination);
		REQUIRE(session->abort().has_value());
	}
#endif

	SECTION("publication failure")
	{
		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		stageAll(*session);
		const auto committed = session->commit(ReplacementMode::RequireAbsent, CommitDurability::NoFlush);
		REQUIRE(!committed.has_value());
		CHECK(committed.error().action == FailedAction::PublishDestination);
		CHECK(committed.error().filesystemError.category == FileErrorCategory::AlreadyExists);
		REQUIRE(session->abort().has_value());
	}

	CHECK(readFileContents(base % "/dest.bin") == oldContents);
	CHECK(stagingFileCount(base) == 0);
}

TEST_CASE("staged copy: begin failures leave nothing behind", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	SECTION("absent source")
	{
		const auto session = CStagedFileCopy::begin(ep(base % "/no-such-file.bin"), ep(base % "/dest.bin"));
		REQUIRE(!session.has_value());
		CHECK(session.error().action == FailedAction::ReadSource);
		CHECK(session.error().filesystemError.category == FileErrorCategory::NotFound);
	}

#ifndef _WIN32
	SECTION("FIFO source")
	{
		if (specialFilesUnsupportedByFilesystem(base))
			return;

		const QByteArray fifoPath = QFile::encodeName(base % "/source-fifo");
		REQUIRE(::mkfifo(fifoPath.constData(), 0600) == 0);

		// If nonblocking open regresses, release the stuck reader so this test fails instead of hanging the suite.
		CInterruptableThread blockingOpenFailsafe{ "FIFO open failsafe" };
		blockingOpenFailsafe.start([fifoPath](const std::atomic<bool>& cancellationRequested) {
			while (!cancellationRequested.load())
			{
				const int writer = ::open(fifoPath.constData(), O_WRONLY | O_NONBLOCK);
				if (writer != -1)
				{
					(void)::close(writer);
					return;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
			}
		});

		const auto session = CStagedFileCopy::begin(ep(base % "/source-fifo"), ep(base % "/dest.bin"));
		blockingOpenFailsafe.requestCancellation();
		blockingOpenFailsafe.join();
		REQUIRE(!session.has_value());
		CHECK(session.error().action == FailedAction::ReadSource);
		CHECK(session.error().filesystemError.category == FileErrorCategory::Unsupported);
	}
#endif

	SECTION("metadata capture failure")
	{
		writeTestFile(base % "/source.bin", patternedContents(1000));

		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_CaptureMetadata_Native, accessDeniedCode);

		const auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(!session.has_value());
		CHECK(session.error().action == FailedAction::PreserveFileMetadata);
		CHECK(session.error().filesystemError.category == FileErrorCategory::PermissionDenied);
	}

	CHECK(entryAbsent(base % "/dest.bin"));
	CHECK(stagingFileCount(base) == 0);
}

TEST_CASE("staged copy: a failed transfer and its failed staging cleanup are reported separately", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	writeTestFile(base % "/source.bin", patternedContents(1000));

	CFaultHookScope scope;
	scope.forceNativeError(Point::StagedCopy_WriteStaging_Native, diskFullCode);
	scope.forceNativeError(Point::StagedCopy_RemoveStaging_Native, ioFailureCode);

	auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
	REQUIRE(session.has_value());
	const auto transferred = transfer(*session);
	REQUIRE(!transferred.has_value());
	CHECK(transferred.error().action == FailedAction::WriteDestination);
	CHECK(transferred.error().filesystemError.category == FileErrorCategory::NotEnoughSpace);

	const auto aborted = session->abort();
	REQUIRE(!aborted.has_value());
	CHECK(aborted.error().action == FailedAction::CleanupStaging);
	CHECK(aborted.error().filesystemError.category == FileErrorCategory::IoFailure);

	removeLeftoverStagingFiles(base);
}

TEST_CASE("staged copy: late destination appearance vs authorized replacement", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray newContents = patternedContents(5000);
	writeTestFile(base % "/source.bin", newContents);

	auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
	REQUIRE(session.has_value());
	stageAll(*session);

	// The destination appears after staging is complete but before publication
	const QByteArray sneakedContents{ "SNEAKED IN" };
	writeTestFile(base % "/dest.bin", sneakedContents);

	SECTION("require-absent publication refuses")
	{
		const auto committed = session->commit(ReplacementMode::RequireAbsent, CommitDurability::NoFlush);
		REQUIRE(!committed.has_value());
		CHECK(committed.error().action == FailedAction::PublishDestination);
		CHECK(committed.error().filesystemError.category == FileErrorCategory::AlreadyExists);
		REQUIRE(session->abort().has_value());
		CHECK(readFileContents(base % "/dest.bin") == sneakedContents);
	}

	SECTION("authorized replacement replaces atomically")
	{
		REQUIRE(session->commit(ReplacementMode::ReplaceExistingFile, CommitDurability::NoFlush).has_value());
		CHECK(readFileContents(base % "/dest.bin") == newContents);
	}

	CHECK(stagingFileCount(base) == 0);
}

//
// Required metadata
//

TEST_CASE("staged copy: transfers permissions and every settable timestamp", "[stagedcopy][metadata]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray contents = patternedContents(2000);
	writeTestFile(base % "/source.bin", contents);
	REQUIRE(setEntryTimes(base % "/source.bin",
		{ .creation = thin_io::timestamp{ .seconds = 1'400'000'000 }, .last_access = {}, .last_write = thin_io::timestamp{ .seconds = 1'600'000'000 } }));
#ifndef _WIN32
	REQUIRE(::chmod(QFile::encodeName(base % "/source.bin").constData(), 0754) == 0);
#endif

	// A name no test has deleted recently: FAT32 gives a file renamed to a recently deleted name that name's
	// creation time, even when the deleted file was in another, since removed directory.
	const QString destination = base % "/dest-" % QUuid::createUuid().toString(QUuid::WithoutBraces) % ".bin";
	REQUIRE(copyFile(base % "/source.bin", destination).has_value());
	CHECK(readFileContents(destination) == contents);

	const auto destinationTimes = getEntryTimes(destination);
	REQUIRE(destinationTimes.has_value());
	REQUIRE(destinationTimes->last_write.is_set());
#ifdef __APPLE__
	if (QStorageInfo{ base }.fileSystemType() != "msdos") // Known defect: see core-engine.md
#endif
		CHECK(destinationTimes->last_write.seconds == 1'600'000'000);
	if constexpr (thin_io::creation_time_settable)
	{
		REQUIRE(destinationTimes->creation.is_set());
		CHECK(destinationTimes->creation.seconds == 1'400'000'000);
	}

#ifndef _WIN32
	if (!filesystemIsFatFamily(base)) // No permission bits there
		CHECK(entryPermissionMode(destination) == 0754u);
#endif
}

#ifdef _WIN32
TEST_CASE("staged copy: a source resized through a handle that was open before the copy", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	// Far larger than what CopyFileEx reads ahead of its progress reports
	const QByteArray contents = patternedContents(32 * 1024 * 1024);
	writeTestFile(base % "/source.bin", contents);
	QFile writer{ base % "/source.bin" };
	REQUIRE(writer.open(QFile::ReadWrite));

	auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
	REQUIRE(session.has_value());

	bool resized = false;
	uint64_t copied = 0;
	const auto transferWithResize = [&](const qint64 newSize) {
		return transfer(*session, [&, newSize](const uint64_t bytesCopied) {
			copied += bytesCopied;
			if (!resized && copied != 0)
			{
				REQUIRE(writer.resize(newSize));
				resized = true;
			}
			return true;
		});
	};

	SECTION("shorter: the copy fails")
	{
		const auto transferred = transferWithResize(2 * 1024 * 1024 + 1000);
		REQUIRE(!transferred.has_value());
		// On NTFS CopyFileEx succeeds; another filesystem may make it fail
		const FailedAction action = transferred.error().action;
		CHECK((action == FailedAction::ReadSource || action == FailedAction::CopyContents));
		CHECK(session->abort().has_value());
		CHECK(entryAbsent(base % "/dest.bin"));
	}

	SECTION("longer: the progress stays within the captured size")
	{
		CHECK(transferWithResize(contents.size() + 2 * 1024 * 1024).has_value());
		CHECK(copied <= static_cast<uint64_t>(contents.size()));
		CHECK(session->commit(ReplacementMode::RequireAbsent, CommitDurability::NoFlush).has_value());
		CHECK(readFileContents(base % "/dest.bin").startsWith(contents));
	}

	CHECK(resized);
	CHECK(stagingFileCount(base) == 0);
}

TEST_CASE("staged copy: Windows attribute fidelity", "[stagedcopy][metadata]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const int size = GENERATE(0, 100, 512 * 1024 - 1, 512 * 1024); // The last one is hidden while it is being copied
	const CommitDurability durability = GENERATE(CommitDurability::NoFlush, CommitDurability::FlushBeforePublish);
	CAPTURE(size, durability == CommitDurability::FlushBeforePublish);

	SECTION("hidden, system, and read-only transfer")
	{
		writeTestFile(base % "/special.bin", patternedContents(size));
		setEntryAttributes(base % "/special.bin", FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_READONLY);

		REQUIRE(copyFile(base % "/special.bin", base % "/special-copy.bin", ReplacementMode::RequireAbsent, durability).has_value());

		const DWORD copyAttributes = entryAttributes(base % "/special-copy.bin");
		CHECK((copyAttributes & FILE_ATTRIBUTE_HIDDEN) != 0);
		CHECK((copyAttributes & FILE_ATTRIBUTE_SYSTEM) != 0);
		CHECK((copyAttributes & FILE_ATTRIBUTE_READONLY) != 0);

		// Restore writability so the temporary directory can be cleaned up
		setEntryAttributes(base % "/special.bin", FILE_ATTRIBUTE_NORMAL);
		setEntryAttributes(base % "/special-copy.bin", FILE_ATTRIBUTE_NORMAL);
	}

	SECTION("alternate data streams transfer, whatever the size")
	{
		writeTestFile(base % "/streams.bin", patternedContents(size));
		if (!volumeHasAlternateStreams(base % "/streams.bin"))
		{
			WARN("The test filesystem has no alternate data streams");
			return;
		}
		const QString zoneIdentifier = QStringLiteral(":Zone.Identifier");
		writeTestFile(base % "/streams.bin" % zoneIdentifier, QByteArray{ "[ZoneTransfer]" });

		REQUIRE(copyFile(base % "/streams.bin", base % "/streams-copy.bin", ReplacementMode::RequireAbsent, durability).has_value());

		CHECK(readFileContents(base % "/streams-copy.bin") == patternedContents(size));
		CHECK(readFileContents(base % "/streams-copy.bin" % zoneIdentifier) == QByteArray{ "[ZoneTransfer]" });
	}

	SECTION("a plain source yields a plain visible file despite the hidden staging")
	{
		writeTestFile(base % "/plain.bin", patternedContents(size));

		REQUIRE(copyFile(base % "/plain.bin", base % "/plain-copy.bin", ReplacementMode::RequireAbsent, durability).has_value());

		const DWORD copyAttributes = entryAttributes(base % "/plain-copy.bin");
		CHECK((copyAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_READONLY)) == 0);
	}

	SECTION("only a large staging file is hidden")
	{
		writeTestFile(base % "/plain.bin", patternedContents(size));

		auto session = CStagedFileCopy::begin(ep(base % "/plain.bin"), ep(base % "/plain-copy.bin"));
		REQUIRE(session.has_value());
		stageAll(*session);
		const QStringList visible = QDir{ base }.entryList({ QStringLiteral(".file-commander-copy-*") }, QDir::Files);
		CHECK(stagingFileCount(base) == 1);
		CHECK(visible.isEmpty() == (size >= 512 * 1024));
		REQUIRE(session->abort().has_value());
	}
}
#endif

#ifndef _WIN32
TEST_CASE("staged copy: a file-link source materializes the followed target with the target's metadata", "[stagedcopy][metadata][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	if (linksUnsupportedByFilesystem(base))
		return;

	SECTION("healthy link")
	{
		const QByteArray targetContents = patternedContents(4000);
		writeTestFile(base % "/target.bin", targetContents);
		REQUIRE(::chmod(QFile::encodeName(base % "/target.bin").constData(), 0640) == 0);
		REQUIRE(setEntryTimes(base % "/target.bin", { .creation = {}, .last_access = {}, .last_write = thin_io::timestamp{ .seconds = 1'500'000'000 } }));
		REQUIRE(QFile::link(base % "/target.bin", base % "/link.bin"));

		REQUIRE(copyFile(base % "/link.bin", base % "/dest.bin").has_value());

		CHECK(snapshotOf(base % "/dest.bin").kind == OperationEntryKind::RegularFile); // Materialized, not a link copy
		CHECK(readFileContents(base % "/dest.bin") == targetContents);
		CHECK(entryPermissionMode(base % "/dest.bin") == 0640u);
		const auto destinationTimes = getEntryTimes(base % "/dest.bin");
		REQUIRE(destinationTimes.has_value());
		CHECK(destinationTimes->last_write.seconds == 1'500'000'000);

		// The link and its target are untouched
		CHECK(snapshotOf(base % "/link.bin").kind == OperationEntryKind::FileLink);
		CHECK(readFileContents(base % "/target.bin") == targetContents);
		CHECK(entryPermissionMode(base % "/target.bin") == 0640u);
	}

	SECTION("broken link fails as an ordinary source-read failure")
	{
		REQUIRE(QFile::link(base % "/gone.bin", base % "/broken-link.bin"));

		const auto session = CStagedFileCopy::begin(ep(base % "/broken-link.bin"), ep(base % "/dest.bin"));
		REQUIRE(!session.has_value());
		CHECK(session.error().action == FailedAction::ReadSource);
		CHECK(session.error().filesystemError.category == FileErrorCategory::NotFound);
		CHECK(entryAbsent(base % "/dest.bin"));
	}

	CHECK(stagingFileCount(base) == 0);
}
#endif

#ifdef _WIN32
TEST_CASE("staged copy: a file-symlink source materializes the followed target with the target's metadata", "[stagedcopy][metadata][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	if (symlinkCreationUnavailable(base))
		return;

	SECTION("healthy link")
	{
		const QByteArray targetContents = patternedContents(4000);
		writeTestFile(base % "/target.bin", targetContents);
		// Set on the target and nowhere else: a copy carrying either one proves metadata capture followed the link.
		setEntryAttributes(base % "/target.bin", FILE_ATTRIBUTE_HIDDEN);
		REQUIRE(setEntryTimes(base % "/target.bin", { .creation = {}, .last_access = {}, .last_write = thin_io::timestamp{ .seconds = 1'500'000'000 } }));
		REQUIRE(createFileSymlink(base % "/target.bin", base % "/link.bin"));

		REQUIRE(copyFile(base % "/link.bin", base % "/dest.bin").has_value());

		CHECK(snapshotOf(base % "/dest.bin").kind == OperationEntryKind::RegularFile); // Materialized, not a link copy
		CHECK(readFileContents(base % "/dest.bin") == targetContents);
		CHECK((entryAttributes(base % "/dest.bin") & FILE_ATTRIBUTE_HIDDEN) != 0);
		const auto destinationTimes = getEntryTimes(base % "/dest.bin");
		REQUIRE(destinationTimes.has_value());
		CHECK(destinationTimes->last_write.seconds == 1'500'000'000);

		// The link is still a link, and the target still holds what it held
		CHECK(snapshotOf(base % "/link.bin").kind == OperationEntryKind::FileLink);
		CHECK(readFileContents(base % "/target.bin") == targetContents);
	}

	SECTION("broken link fails as an ordinary source-read failure")
	{
		REQUIRE(createFileSymlink(base % "/gone.bin", base % "/broken-link.bin"));

		const auto session = CStagedFileCopy::begin(ep(base % "/broken-link.bin"), ep(base % "/dest.bin"));
		REQUIRE(!session.has_value());
		CHECK(session.error().action == FailedAction::ReadSource);
		CHECK(session.error().filesystemError.category == FileErrorCategory::NotFound);
		CHECK(entryAbsent(base % "/dest.bin"));
	}

	CHECK(stagingFileCount(base) == 0);
}
#endif

//
// Destination link and alias entries
//

TEST_CASE("staged copy: replacing a hard-link alias replaces only that pathname", "[stagedcopy][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray aliasContents{ "ALIASED DATA" };
	writeTestFile(base % "/original.bin", aliasContents);

	if (linksUnsupportedByFilesystem(base))
		return;

	REQUIRE(createHardLink(base % "/original.bin", base % "/alias.bin"));

	const QByteArray newContents = patternedContents(3000);
	writeTestFile(base % "/source.bin", newContents);

	REQUIRE(copyFile(base % "/source.bin", base % "/alias.bin", ReplacementMode::ReplaceExistingFile).has_value());

	CHECK(readFileContents(base % "/alias.bin") == newContents);
	CHECK(readFileContents(base % "/original.bin") == aliasContents); // The other alias still holds the old data
}

#ifndef _WIN32
TEST_CASE("staged copy: replacing a symlink destination replaces the link entry and not the target", "[stagedcopy][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	if (linksUnsupportedByFilesystem(base))
		return;

	const QByteArray targetContents{ "LINK TARGET" };
	writeTestFile(base % "/target.bin", targetContents);
	REQUIRE(QFile::link(base % "/target.bin", base % "/dest-link.bin"));

	const QByteArray newContents = patternedContents(2000);
	writeTestFile(base % "/source.bin", newContents);

	REQUIRE(copyFile(base % "/source.bin", base % "/dest-link.bin", ReplacementMode::ReplaceExistingFile).has_value());

	CHECK(snapshotOf(base % "/dest-link.bin").kind == OperationEntryKind::RegularFile); // The link entry is gone
	CHECK(readFileContents(base % "/dest-link.bin") == newContents);
	CHECK(readFileContents(base % "/target.bin") == targetContents);
}
#endif

//
// Preallocation and durability policies
//

TEST_CASE("staged copy: unsupported preallocation is best-effort; real exhaustion is fatal", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray contents = patternedContents(5000);
	writeTestFile(base % "/source.bin", contents);

#ifndef _WIN32
	SECTION("filesystem cannot service the request - invalid-argument form")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_PreallocateStaging_Native, invalidArgumentCode);

		REQUIRE(copyFile(base % "/source.bin", base % "/dest.bin").has_value());
		CHECK(readFileContents(base % "/dest.bin") == contents);
	}

	SECTION("filesystem cannot service the request - unsupported-call form")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_PreallocateStaging_Native, unsupportedCode);

		REQUIRE(copyFile(base % "/source.bin", base % "/dest.bin").has_value());
		CHECK(readFileContents(base % "/dest.bin") == contents);
	}

	SECTION("storage exhaustion at preallocation is fatal")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_PreallocateStaging_Native, diskFullCode);

		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		const auto transferred = transfer(*session);
		REQUIRE(!transferred.has_value());
		CHECK(transferred.error().action == FailedAction::PrepareStagingFile);
		CHECK(transferred.error().filesystemError.category == FileErrorCategory::NotEnoughSpace);
		REQUIRE(session->abort().has_value());
		CHECK(stagingFileCount(base) == 0);
	}
#endif

	SECTION("storage exhaustion during the transfer is fatal")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_WriteStaging_Native, diskFullCode);

		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		const auto transferred = transfer(*session);
		REQUIRE(!transferred.has_value());
		CHECK(transferred.error().action == FailedAction::WriteDestination);
		CHECK(transferred.error().filesystemError.category == FileErrorCategory::NotEnoughSpace);
		REQUIRE(session->abort().has_value());
		CHECK(stagingFileCount(base) == 0);
	}
}

TEST_CASE("staged copy: a read-only source's copy can be flushed", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QString source = base % "/source.bin", destination = base % "/dest.bin";
	writeTestFile(source, patternedContents(1000));
#ifdef _WIN32
	setEntryAttributes(source, FILE_ATTRIBUTE_READONLY);
#else
	REQUIRE(::chmod(QFile::encodeName(source).constData(), 0444) == 0);
#endif

	REQUIRE(copyFile(source, destination, ReplacementMode::RequireAbsent, CommitDurability::FlushBeforePublish).has_value());
	CHECK(readFileContents(destination) == patternedContents(1000));

	// Restore writability so the temporary directory can be cleaned up
#ifdef _WIN32
	CHECK((entryAttributes(destination) & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN)) == FILE_ATTRIBUTE_READONLY);
	setEntryAttributes(source, FILE_ATTRIBUTE_NORMAL);
	setEntryAttributes(destination, FILE_ATTRIBUTE_NORMAL);
#else
	if (!filesystemIsFatFamily(base)) // No permission bits there
		CHECK(entryPermissionMode(destination) == 0444u);
	REQUIRE(::chmod(QFile::encodeName(source).constData(), 0644) == 0);
	REQUIRE(::chmod(QFile::encodeName(destination).constData(), 0644) == 0);
#endif
}

TEST_CASE("staged copy: an exception from the progress callback leaves nothing behind", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	writeTestFile(base % "/source.bin", patternedContents(100'000));
	{
		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		CHECK_THROWS_AS(transfer(*session, [](uint64_t) -> bool { throw std::runtime_error{ "from the callback" }; }), std::runtime_error);
	}

	CHECK(stagingFileCount(base) == 0);
	CHECK(entryAbsent(base % "/dest.bin"));
}

TEST_CASE("staged copy: the data flush runs exactly when the durability policy demands it", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	writeTestFile(base % "/source.bin", patternedContents(1000));

	SECTION("fresh copy does not flush")
	{
		CFaultHookScope scope;
		REQUIRE(copyFile(base % "/source.bin", base % "/dest.bin", ReplacementMode::RequireAbsent, CommitDurability::NoFlush).has_value());
		CHECK(scope.arrivalCount(Point::StagedCopy_FlushStaging_Native) == 0);
	}

	SECTION("move/replacement durability flushes before publication")
	{
		CFaultHookScope scope;
		REQUIRE(copyFile(base % "/source.bin", base % "/dest.bin", ReplacementMode::RequireAbsent, CommitDurability::FlushBeforePublish).has_value());
		CHECK(scope.arrivalCount(Point::StagedCopy_FlushStaging_Native) == 1);
	}
}

//
// Abort and destructor cleanup
//

TEST_CASE("staged copy: explicit abort removes staging and touches nothing else", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray contents = patternedContents(100'000);
	writeTestFile(base % "/source.bin", contents);

	SECTION("mid-transfer abort")
	{
		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		const uint64_t cancelFrom = GENERATE(uint64_t{ 0 }, uint64_t{ 1 }); // Before any contents, or after the first portion
		REQUIRE(transfer(*session, [&](const uint64_t bytesCopied) { return bytesCopied < cancelFrom; }) == CStagedFileCopy::TransferResult::Cancelled);

		REQUIRE(session->abort().has_value());
		CHECK(stagingFileCount(base) == 0);
		CHECK(entryAbsent(base % "/dest.bin"));
		CHECK(readFileContents(base % "/source.bin") == contents);
	}

	SECTION("cleanup failure is reported as CleanupStaging")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_RemoveStaging_Native, ioFailureCode);

		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		stageAll(*session);

		const auto aborted = session->abort();
		REQUIRE(!aborted.has_value());
		CHECK(aborted.error().action == FailedAction::CleanupStaging);
		CHECK(aborted.error().filesystemError.category == FileErrorCategory::IoFailure);

		// The report is truthful: the staging file really is still there; clean it up manually
		CHECK(stagingFileCount(base) == 1);
		removeLeftoverStagingFiles(base);
	}

	SECTION("a permission-denied removal is remediated by restoring writability")
	{
		CFaultHookScope scope;
		scope.forceNativeError(Point::StagedCopy_RemoveStaging_Native, accessDeniedCode);

		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		stageAll(*session);

		REQUIRE(session->abort().has_value()); // The retry after the writability fix succeeds
		CHECK(stagingFileCount(base) == 0);
	}
}

TEST_CASE("staged copy: abort after a failed publication of a read-only source's copy", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	// The staging file inherits the source's read-only permission during commit; when publication then
	// fails, cleanup must still be able to remove it.
	writeTestFile(base % "/source.bin", patternedContents(1000));
	writeTestFile(base % "/dest.bin", QByteArray{ "OCCUPIED" });
#ifdef _WIN32
	setEntryAttributes(base % "/source.bin", FILE_ATTRIBUTE_READONLY);
#else
	REQUIRE(::chmod(QFile::encodeName(base % "/source.bin").constData(), 0444) == 0);
#endif

	auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
	REQUIRE(session.has_value());
	stageAll(*session);
	const auto committed = session->commit(ReplacementMode::RequireAbsent, CommitDurability::NoFlush);
	REQUIRE(!committed.has_value());
	CHECK(committed.error().action == FailedAction::PublishDestination);

	REQUIRE(session->abort().has_value());
	CHECK(stagingFileCount(base) == 0);
	CHECK(readFileContents(base % "/dest.bin") == QByteArray{ "OCCUPIED" });

	// Restore writability so the temporary directory can be cleaned up
#ifdef _WIN32
	setEntryAttributes(base % "/source.bin", FILE_ATTRIBUTE_NORMAL);
#else
	REQUIRE(::chmod(QFile::encodeName(base % "/source.bin").constData(), 0644) == 0);
#endif
}

TEST_CASE("staged copy: the destructor cleans up an unfinished session", "[stagedcopy]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	writeTestFile(base % "/source.bin", patternedContents(100'000));

	CFaultHookScope scope;
	{
		auto session = CStagedFileCopy::begin(ep(base % "/source.bin"), ep(base % "/dest.bin"));
		REQUIRE(session.has_value());
		stageAll(*session);
		CHECK(stagingFileCount(base) == 1);
	}

	CHECK(scope.arrivalCount(Point::StagedCopy_RemoveStaging_Native) == 1); // The destructor's fallback cleanup ran
	CHECK(stagingFileCount(base) == 0);
	CHECK(entryAbsent(base % "/dest.bin"));
}
