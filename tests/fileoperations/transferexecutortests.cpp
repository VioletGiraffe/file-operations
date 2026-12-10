// WP5: the recursive copy executor - the composed behavior of resolver, tree builder, staged copy,
// context policy, outcome aggregation, accounting, timestamps, and progress.

#include "fileoperations/coperationexecutioncontext.h"
#include "fileoperations/fileoperationtexts.h"
#include "fileoperations/operationtesthooks.h"

#include "fileoperationtesthelpers.h"

// test_utils
#include "ctestfoldergenerator.h"


// Submodule includes
#include "compiler/compiler_warnings_control.h"


DISABLE_COMPILER_WARNINGS
#include <QFileInfo>
#include <QStringBuilder>
#include <QTemporaryDir>
RESTORE_COMPILER_WARNINGS

#ifndef _WIN32
#include <errno.h>
#include <sys/stat.h> // mkfifo
#endif

#include <atomic>
#include <chrono>
#include <thread>

using OperationTestHooks::CFaultHookScope;
using OperationTestHooks::Point;

namespace
{

#ifdef _WIN32
constexpr NativeErrorCode accessDeniedCode = ERROR_ACCESS_DENIED;
constexpr NativeErrorCode existsCode = ERROR_FILE_EXISTS;
constexpr NativeErrorCode ioFailureCode = ERROR_GEN_FAILURE;
constexpr NativeErrorCode diskFullCode = ERROR_DISK_FULL;
#else
constexpr NativeErrorCode accessDeniedCode = EACCES;
constexpr NativeErrorCode existsCode = EEXIST;
constexpr NativeErrorCode ioFailureCode = EIO;
constexpr NativeErrorCode diskFullCode = ENOSPC;
#endif

// Copied in at least two portions. CopyFileEx ignores the chunk size and copied 200 KB in one portion on the CI's Windows Server 2025.
constexpr int multiPortionFileSize = 1'500'000;

} // namespace

TEST_CASE("copy executor: files / trees / multiple roots", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	SECTION("exact-entry file copy")
	{
		const QByteArray contents = patternedContents(3000);
		writeTestFile(base % "/a.bin", contents);

		OperationScript script;
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/copied.bin");
		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 1);
		CHECK(summary.transferredBytes == 3000);
		CHECK(readFileContents(base % "/copied.bin") == contents);
		CHECK(script.seenRequests.empty());
	}

	SECTION("exact-entry file copy silently creates missing destination parents")
	{
		const QByteArray contents = patternedContents(3000);
		writeTestFile(base % "/a.bin", contents);

		OperationScript script;
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/new/deep/copied.bin");
		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(readFileContents(base % "/new/deep/copied.bin") == contents);
		CHECK(script.seenRequests.empty());
	}

	SECTION("into-directory file copy silently creates the missing destination chain")
	{
		const QByteArray contents = patternedContents(3000);
		writeTestFile(base % "/a.bin", contents);

		OperationScript script;
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/new/deep");
		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(readFileContents(base % "/new/deep/a.bin") == contents);
		CHECK(script.seenRequests.empty());
	}

	SECTION("an occupied destination parent uses the directory-creation failure policy")
	{
		writeTestFile(base % "/a.bin", patternedContents(100));
		writeTestFile(base % "/occupied", QByteArray{ "OLD" });

		OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/occupied/copied.bin");
		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.skippedItems == 1);
		CHECK(entryAbsent(base % "/occupied/copied.bin"));
		REQUIRE(script.seenRequests.size() == 1);
		CHECK(script.seenRequests[0].issue.kind == IssueKind::ActionFailed);
		REQUIRE(script.seenRequests[0].issue.failure.has_value());
		CHECK(script.seenRequests[0].issue.failure->action == FailedAction::CreateDestinationDirectory);
	}

	SECTION("an uninspectable destination is an inspection failure, retryable")
	{
		const QByteArray contents = patternedContents(100);
		writeTestFile(base % "/a.bin", contents);

		CFaultHookScope hooks;
		hooks.forceNativeError(Point::InspectEntry_Native, accessDeniedCode, 1, 1); // The first inspection is the source root's

		OperationScript script{ .decisions = { act(DecisionAction::Retry) } };
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/copied.bin");
		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(readFileContents(base % "/copied.bin") == contents);
		REQUIRE(script.seenRequests.size() == 1);
		REQUIRE(script.seenRequests[0].issue.failure.has_value());
		CHECK(script.seenRequests[0].issue.failure->action == FailedAction::InspectDestination);
		CHECK(script.seenRequests[0].issue.failure->path == ep(base % "/copied.bin"));
		CHECK(script.seenPlans.empty()); // Planning met the failure live; an empty plan is never presented
	}

	SECTION("empty and multi-chunk files")
	{
		writeTestFile(base % "/empty.bin", {});
		writeTestFile(base % "/large.bin", patternedContents(300'000));
		REQUIRE(QDir{}.mkpath(base % "/dest"));

		OperationScript script;
		const auto summary = runCopy(script, { base % "/empty.bin", base % "/large.bin" }, DestinationIntent::IntoDirectory, base % "/dest");
		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 2);
		CHECK(readFileContents(base % "/dest/empty.bin").isEmpty());
		CHECK(readFileContents(base % "/dest/large.bin") == patternedContents(300'000));
	}

	SECTION("a directory root and a file root together")
	{
		REQUIRE(QDir{}.mkpath(base % "/src/sub"));
		writeTestFile(base % "/src/one.bin", patternedContents(100));
		writeTestFile(base % "/src/sub/two.bin", patternedContents(200));
		writeTestFile(base % "/solo.bin", patternedContents(300));
		REQUIRE(QDir{}.mkpath(base % "/dest"));

		OperationScript script;
		const auto summary = runCopy(script, { base % "/src", base % "/solo.bin" }, DestinationIntent::IntoDirectory, base % "/dest");
		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 5); // src, one.bin, sub, two.bin, solo.bin
		CHECK(summary.transferredBytes == 600);
		requireEqualTrees(base % "/src", base % "/dest/src");
		CHECK(readFileContents(base % "/dest/solo.bin") == patternedContents(300));
		CHECK(stagingFileCount(base % "/dest") == 0);
	}
}

TEST_CASE("copy executor: random tree round-trip", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	INFO("Random seed: " << g_randomSeed);
	REQUIRE(QDir{}.mkpath(base % "/src"));

	CTestFolderGenerator generator;
	generator.setSeed(g_randomSeed);
	const auto tree = generator.generateRandomTree(base % "/src",
		{ .numFiles = 50, .numFolders = 12, .maxFileSize = 8000, .chunkSize = defaultTransferChunkSize });
	REQUIRE(tree.has_value());
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	// Nothing else here vouches for the generator, and every assertion below trusts the counts it reports.
	REQUIRE(countTreeEntries(base % "/src") == tree->files.size() + tree->folders.size());

	OperationScript script;
	const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");
	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == tree->files.size() + tree->folders.size() + 1); // Every entry plus the root itself
	CHECK(summary.transferredBytes == tree->totalBytes);
	CHECK(summary.skippedItems == 0);
	requireEqualTrees(base % "/src", base % "/dest/src");
}

TEST_CASE("copy executor: a tree whose paths exceed MAX_PATH", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	INFO("Random seed: " << g_randomSeed);
	REQUIRE(QDir{}.mkpath(base % "/src"));

	// Past Windows' 260-character limit, which only the \\?\ prefix gets beyond - and the destination side goes
	// further still, since the staging name a copy appends is longer than the final one.
	CTestFolderGenerator generator;
	generator.setSeed(g_randomSeed);
	const auto tree = generator.generateRandomTree(base % "/src",
		{ .numFiles = 8, .numFolders = 4, .maxFileSize = 2048, .minPathLength = 400 });
	REQUIRE(tree.has_value());
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	OperationScript script;
	const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");
	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == tree->files.size() + tree->folders.size() + 1);
	CHECK(summary.transferredBytes == tree->totalBytes);
	CHECK(script.seenRequests.empty());
	requireEqualTrees(base % "/src", base % "/dest/src");

	// Removed through the engine rather than left to QTemporaryDir: it covers the delete side of the same boundary,
	// and a tree left behind here would need the \\?\ prefix to delete at all.
	OperationScript cleanupScript;
	CHECK(runDelete(cleanupScript, { base % "/src", base % "/dest" }).status == CompletionStatus::Completed);
	CHECK(entryAbsent(base % "/src"));
	CHECK(entryAbsent(base % "/dest"));
}

TEST_CASE("copy executor: root rename rebases descendants", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src/sub"));
	writeTestFile(base % "/src/sub/deep.bin", patternedContents(700));
	REQUIRE(QDir{}.mkpath(base % "/dest/src")); // The proposed root target collides

	OperationScript script{ .decisions = { Decision{ DecisionAction::Rename, DecisionScope::ThisItem, QStringLiteral("renamed") } } };
	const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(readFileContents(base % "/dest/renamed/sub/deep.bin") == patternedContents(700));
	CHECK(QDir{ base % "/dest/src" }.isEmpty()); // The colliding directory was left alone
}

TEST_CASE("copy executor: a file raced into a directory destination re-enters resolution", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src"));
	writeTestFile(base % "/src/inside.bin", patternedContents(300));
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	CFaultHookScope hooks;
	hooks.armBarrier(Point::CreateDirectory_FinalNative);

	OperationScript script{ .decisions = { Decision{ DecisionAction::Rename, DecisionScope::ThisItem, QStringLiteral("renamed") } } };
	const auto request = makeTransferRequest(TransferKind::Copy, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");
	REQUIRE(request.has_value());
	auto context = makeScriptedContext(script, PrimaryProgressUnit::Bytes);
	CTransferExecutor executor{ context, defaultTransferChunkSize };

	OperationSummary summary;
	std::thread worker{ [&] { summary = executor.run(*request); } };

	REQUIRE(hooks.waitForBarrier(Point::CreateDirectory_FinalNative, std::chrono::milliseconds{ 5000 }));
	writeTestFile(base % "/dest/src", QByteArray{ "RACE" });
	hooks.releaseBarrier(Point::CreateDirectory_FinalNative);
	worker.join();

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == 2);
	REQUIRE(script.seenRequests.size() == 1);
	CHECK(script.seenRequests[0].issue.kind == IssueKind::TypeMismatch);
	REQUIRE(script.seenRequests[0].issue.destination.has_value());
	CHECK(script.seenRequests[0].issue.destination->kind == OperationEntryKind::RegularFile);
	CHECK(readFileContents(base % "/dest/src") == QByteArray{ "RACE" });
	CHECK(readFileContents(base % "/dest/renamed/inside.bin") == patternedContents(300));
}

TEST_CASE("copy executor: a failed destination directory creation is skippable and retryable", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src/sub"));
	writeTestFile(base % "/src/one.bin", patternedContents(100));
	writeTestFile(base % "/src/sub/two.bin", patternedContents(200));
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	CFaultHookScope hooks;
	hooks.forceNativeError(Point::CreateDirectory_FinalNative, accessDeniedCode);

	SECTION("skip after the manifest exists accounts the whole subtree")
	{
		OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.skippedItems == 4); // src, one.bin, sub, two.bin - the root's creation failed after the scan
		CHECK(summary.completedItems == 0);
		REQUIRE(script.seenRequests.size() == 1);
		CHECK(script.seenRequests[0].issue.kind == IssueKind::ActionFailed);
		REQUIRE(script.seenRequests[0].issue.failure.has_value());
		CHECK(script.seenRequests[0].issue.failure->action == FailedAction::CreateDestinationDirectory);
		CHECK(entryAbsent(base % "/dest/src"));
	}

	SECTION("retry re-attempts the same directory")
	{
		OperationScript script{ .decisions = { act(DecisionAction::Retry) } };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 4);
		CHECK(hooks.arrivalCount(Point::CreateDirectory_FinalNative) == 3); // The failed root, its retry, then sub
		requireEqualTrees(base % "/src", base % "/dest/src");
	}
}

TEST_CASE("copy executor: skips leave siblings running and never demote completion", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	SECTION("skipping one colliding file")
	{
		REQUIRE(QDir{}.mkpath(base % "/src"));
		writeTestFile(base % "/src/colliding.bin", patternedContents(100));
		writeTestFile(base % "/src/free.bin", patternedContents(200));
		REQUIRE(QDir{}.mkpath(base % "/dest/src"));
		writeTestFile(base % "/dest/src/colliding.bin", QByteArray{ "OLD" });

		OperationScript script{ .decisions = { act(DecisionAction::Merge), act(DecisionAction::Skip) } };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed); // Skips do not demote
		CHECK(summary.skippedItems == 1);
		CHECK(summary.completedItems == 2); // The merged root directory and free.bin
		CHECK(readFileContents(base % "/dest/src/colliding.bin") == QByteArray{ "OLD" });
		CHECK(readFileContents(base % "/dest/src/free.bin") == patternedContents(200));
	}

	SECTION("skipping a directory root counts its whole scanned subtree")
	{
		REQUIRE(QDir{}.mkpath(base % "/src/deep/deeper"));
		writeTestFile(base % "/src/deep/deeper/x.bin", patternedContents(100));
		REQUIRE(QDir{}.mkpath(base % "/dest/src"));

		OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.skippedItems == 4); // Planning scanned the root before the question was answered
		CHECK(summary.completedItems == 0);
		REQUIRE(script.seenPlans.size() == 1);
		REQUIRE(script.seenPlans[0].size() == 1);
		CHECK(script.seenPlans[0][0].issue.kind == IssueKind::RootDirectoryMerge);
	}
}

TEST_CASE("copy executor: same-object roots are silently already satisfied", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray contents = patternedContents(500);
	writeTestFile(base % "/a.bin", contents);

	if (linksUnsupportedByFilesystem(base))
		return;

	REQUIRE(createHardLink(base % "/a.bin", base % "/alias.bin"));

	OperationScript script;
	const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/alias.bin");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.alreadySatisfiedItems == 1);
	CHECK(summary.completedItems == 0);
	CHECK(script.seenRequests.empty());
	CHECK(readFileContents(base % "/alias.bin") == contents);
}

TEST_CASE("copy executor: a destination inside its source directory is refused by identity", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src/sub"));
	writeTestFile(base % "/src/x.bin", patternedContents(300));
	writeTestFile(base % "/other.bin", patternedContents(200));

	// Neither spelling below is a lexical descendant of the source, so request validation accepts both.
	SECTION("through a directory link aliasing the source; the other root still copies")
	{
		if (linksUnsupportedByFilesystem(base))
			return;

		REQUIRE(createDirectoryLink(base % "/src", base % "/alias"));

		OperationScript script;
		const auto summary = runCopy(script, { base % "/src", base % "/other.bin" }, DestinationIntent::IntoDirectory, base % "/alias/sub");

		CHECK(summary.status == CompletionStatus::Failed);
		CHECK(summary.failedItems == 1);
		REQUIRE(summary.representativeFailures.size() == 1);
		CHECK(summary.representativeFailures.front().failure.filesystemError.category == FileErrorCategory::Unsupported);
		CHECK(script.seenRequests.empty());
		CHECK(entryAbsent(base % "/src/sub/src"));

		CHECK(summary.completedItems == 1);
		CHECK(readFileContents(base % "/src/sub/other.bin") == patternedContents(200));
	}

	SECTION("through a case-variant spelling")
	{
		if (!QFileInfo::exists(base % "/SRC"))
		{
			WARN("The test volume is case-sensitive: a case-variant spelling addresses no entry");
			return;
		}

		OperationScript script;
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/SRC/sub");

		CHECK(summary.status == CompletionStatus::Failed);
		CHECK(summary.failedItems == 1);
		CHECK(script.seenRequests.empty());
		CHECK(entryAbsent(base % "/src/sub/src"));
	}
}

TEST_CASE("outcome aggregation follows the exact precedence", "[executor]")
{
	using enum NodeOutcome;

	// Cancelled wins over everything, Failed over the rest, skipped/partial children make Partial
	CHECK(aggregateChildOutcome(Completed, Cancelled) == Cancelled);
	CHECK(aggregateChildOutcome(Failed, Cancelled) == Cancelled);
	CHECK(aggregateChildOutcome(Cancelled, Completed) == Cancelled);
	CHECK(aggregateChildOutcome(Completed, Failed) == Failed);
	CHECK(aggregateChildOutcome(Partial, Failed) == Failed);
	CHECK(aggregateChildOutcome(Failed, Skipped) == Failed); // Failure is never diluted to Partial
	CHECK(aggregateChildOutcome(Completed, Skipped) == Partial);
	CHECK(aggregateChildOutcome(Completed, Partial) == Partial);
	CHECK(aggregateChildOutcome(Partial, Completed) == Partial); // Partial is sticky
	CHECK(aggregateChildOutcome(Completed, AlreadySatisfied) == Completed); // Satisfied work prevents nothing
	CHECK(aggregateChildOutcome(Completed, Completed) == Completed);
}

TEST_CASE("copy executor: counters count only at the originating node", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	// A deep chain with a skip at the very bottom: ancestors must not multiply the count.
	REQUIRE(QDir{}.mkpath(base % "/src/a/b/c"));
	writeTestFile(base % "/src/a/b/c/colliding.bin", patternedContents(100));
	REQUIRE(QDir{}.mkpath(base % "/dest/src/a/b/c"));
	writeTestFile(base % "/dest/src/a/b/c/colliding.bin", QByteArray{ "OLD" });

	OperationScript script{ .decisions = { act(DecisionAction::Merge), act(DecisionAction::Skip) } };
	const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.skippedItems == 1); // The file, once - not once per ancestor
	CHECK(summary.completedItems == 4); // src (merged), a, b, c (merged silently as descendants)
	CHECK(summary.failedItems == 0);
}

TEST_CASE("copy executor: remembered decisions span items with accurate wording", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src"));
	writeTestFile(base % "/src/one.bin", patternedContents(100));
	writeTestFile(base % "/src/two.bin", patternedContents(200));

	SECTION("Replace All answers the second collision silently")
	{
		REQUIRE(QDir{}.mkpath(base % "/dest/src"));
		writeTestFile(base % "/dest/src/one.bin", QByteArray{ "OLD1" });
		writeTestFile(base % "/dest/src/two.bin", QByteArray{ "OLD2" });

		OperationScript script{ .decisions = { act(DecisionAction::Merge), act(DecisionAction::Replace, DecisionScope::RemainingMatchingIssues) } };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 3);
		CHECK(script.seenRequests.empty());
		REQUIRE(script.seenPlans.size() == 1);
		CHECK(script.seenPlans[0].size() == 3); // The merge and both replacements, planned under the assumed merge
		CHECK(readFileContents(base % "/dest/src/one.bin") == patternedContents(100));
		CHECK(readFileContents(base % "/dest/src/two.bin") == patternedContents(200));
	}

	SECTION("one ActionFailed Skip All spans different failed actions")
	{
		REQUIRE(QDir{}.mkpath(base % "/dest"));

		CFaultHookScope hooks;
		hooks.forceNativeError(Point::StagedCopy_CreateStaging_Native, accessDeniedCode); // Fails whichever file goes first
		hooks.forceNativeError(Point::StagedCopy_WriteStaging_Native, ioFailureCode);     // Fails the other one

		OperationScript script{ .decisions = { act(DecisionAction::Skip, DecisionScope::RemainingMatchingIssues) } };
		const auto summary = runCopy(script, { base % "/src/one.bin", base % "/src/two.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.skippedItems == 2);
		REQUIRE(script.seenRequests.size() == 1); // The second failure was answered by the remembered Skip
		CHECK(script.seenRequests[0].issue.kind == IssueKind::ActionFailed);
		REQUIRE(script.seenRequests[0].issue.failure.has_value());
		CHECK(script.seenRequests[0].issue.failure->action == FailedAction::PrepareStagingFile); // Names the actual stage
	}
}

TEST_CASE("copy executor: Merge All answers the remaining root collisions", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	// Two selected roots, both colliding: descendants merge silently, so only roots can ask twice.
	REQUIRE(QDir{}.mkpath(base % "/srcA"));
	writeTestFile(base % "/srcA/a.bin", patternedContents(100));
	REQUIRE(QDir{}.mkpath(base % "/srcB"));
	writeTestFile(base % "/srcB/b.bin", patternedContents(200));
	REQUIRE(QDir{}.mkpath(base % "/dest/srcA"));
	REQUIRE(QDir{}.mkpath(base % "/dest/srcB"));
	writeTestFile(base % "/dest/srcA/keep.bin", QByteArray{ "KEEP" });

	OperationScript script{ .decisions = { act(DecisionAction::Merge, DecisionScope::RemainingMatchingIssues) } };
	const auto summary = runCopy(script, { base % "/srcA", base % "/srcB" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == 4); // Both merged roots and both files
	CHECK(script.seenRequests.empty());
	REQUIRE(script.seenPlans.size() == 1);
	REQUIRE(script.seenPlans[0].size() == 2); // Both roots' collisions, answered by one Merge All
	CHECK(script.seenPlans[0][0].issue.kind == IssueKind::RootDirectoryMerge);
	CHECK(script.seenPlans[0][1].issue.kind == IssueKind::RootDirectoryMerge);
	CHECK(readFileContents(base % "/dest/srcA/a.bin") == patternedContents(100));
	CHECK(readFileContents(base % "/dest/srcA/keep.bin") == QByteArray{ "KEEP" }); // Merged, not replaced
	CHECK(readFileContents(base % "/dest/srcB/b.bin") == patternedContents(200));
}

TEST_CASE("copy executor: retries restart a fresh staging session", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray contents = patternedContents(1000);
	writeTestFile(base % "/a.bin", contents);

	SECTION("retry after a staging failure succeeds cleanly")
	{
		CFaultHookScope hooks;
		hooks.forceNativeError(Point::StagedCopy_CreateStaging_Native, accessDeniedCode);

		OperationScript script{ .decisions = { act(DecisionAction::Retry) } };
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/copied.bin");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 1);
		CHECK(readFileContents(base % "/copied.bin") == contents);
		CHECK(hooks.arrivalCount(Point::StagedCopy_CreateStaging_Native) == 2); // A genuinely new session
	}

	SECTION("retry after a later-chunk disk-full failure discards partial staging and progress")
	{
		const QByteArray largeContents = patternedContents(multiPortionFileSize);
		writeTestFile(base % "/a.bin", largeContents);

		CFaultHookScope hooks;
		hooks.forceNativeError(Point::StagedCopy_WriteStaging_Native, diskFullCode, 1, 1);

		bool observedCleanupBeforeDecision = false;
		OperationScript script{ .decisions = { act(DecisionAction::Retry) } };
		script.onDecisionRequest = [&](const DecisionRequest& request) {
			CHECK(request.issue.kind == IssueKind::ActionFailed);
			REQUIRE(request.issue.failure.has_value());
			CHECK(request.issue.failure->action == FailedAction::WriteDestination);
			CHECK(request.issue.failure->filesystemError.category == FileErrorCategory::NotEnoughSpace);
			CHECK(entryAbsent(base % "/copied.bin"));
			CHECK(stagingFileCount(base) == 0);
			observedCleanupBeforeDecision = true;
		};

		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/copied.bin");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 1);
		CHECK(readFileContents(base % "/copied.bin") == largeContents);
		CHECK(stagingFileCount(base) == 0);
		CHECK(observedCleanupBeforeDecision);
		CHECK(script.seenRequests.size() == 1);
		CHECK(hooks.forcedErrorConsumed(Point::StagedCopy_WriteStaging_Native));
		CHECK(hooks.arrivalCount(Point::StagedCopy_CreateStaging_Native) == 2);

		uint64_t discardedAttemptBytes = 0;
		bool sawRetryFromZero = false;
		for (const ProgressSnapshot& snapshot : script.progress)
		{
			CHECK(snapshot.bytesProcessed <= static_cast<uint64_t>(largeContents.size()));
			if (snapshot.phase != OperationPhase::Working || !snapshot.currentEntry.has_value())
				continue;
			if (!sawRetryFromZero && snapshot.currentEntryBytesProcessed > discardedAttemptBytes)
				discardedAttemptBytes = snapshot.currentEntryBytesProcessed;
			else if (discardedAttemptBytes > 0 && snapshot.currentEntryBytesProcessed == 0)
				sawRetryFromZero = true;
		}
		CHECK(discardedAttemptBytes > 0);
		CHECK(sawRetryFromZero);
		CHECK(summary.transferredBytes == static_cast<uint64_t>(largeContents.size()) + discardedAttemptBytes);
	}

	SECTION("replacement authorization does not answer a later publication failure")
	{
		writeTestFile(base % "/taken.bin", QByteArray{ "OLD" });

		CFaultHookScope hooks;
		hooks.forceNativeError(Point::RenameEntry_Native, accessDeniedCode);

		OperationScript script{ .decisions = { act(DecisionAction::Replace), act(DecisionAction::Retry) } };
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/taken.bin");

		CHECK(summary.status == CompletionStatus::Completed);
		REQUIRE(script.seenPlans.size() == 1);
		CHECK(script.seenPlans[0][0].issue.kind == IssueKind::FileReplacement);
		REQUIRE(script.seenRequests.size() == 1);
		CHECK(script.seenRequests[0].issue.kind == IssueKind::ActionFailed); // Not another replacement question
		CHECK(script.seenRequests[0].issue.failure->action == FailedAction::PublishDestination);
		CHECK(readFileContents(base % "/taken.bin") == contents);
	}

	SECTION("a phantom AlreadyExists at publication without a real collision is an ordinary failure")
	{
		CFaultHookScope hooks;
		hooks.forceNativeError(Point::RenameEntry_Native, existsCode);

		OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/copied.bin");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.skippedItems == 1);
		REQUIRE(script.seenRequests.size() == 1);
		CHECK(script.seenRequests[0].issue.kind == IssueKind::ActionFailed); // No re-resolution without a proven collision
		CHECK(stagingFileCount(base) == 0);
	}
}

TEST_CASE("copy executor: a staging preparation failure names the stage that failed", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	writeTestFile(base % "/a.bin", patternedContents(4000));
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	CFaultHookScope hooks;
	FailedAction expectedAction = FailedAction::PreserveFileMetadata;
	FileErrorCategory expectedCategory = FileErrorCategory::PermissionDenied;
	SECTION("source metadata capture")
	{
		hooks.forceNativeError(Point::StagedCopy_CaptureMetadata_Native, accessDeniedCode);
	}
#ifndef _WIN32
	SECTION("preallocation exhausting the volume")
	{
		hooks.forceNativeError(Point::StagedCopy_PreallocateStaging_Native, diskFullCode);
		expectedAction = FailedAction::PrepareStagingFile;
		expectedCategory = FileErrorCategory::NotEnoughSpace;
	}
#endif

	OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
	const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.skippedItems == 1);
	CHECK(summary.warningCount == 0); // Both exits clean up their own staging, if any exists yet
	REQUIRE(script.seenRequests.size() == 1);
	CHECK(script.seenRequests[0].issue.kind == IssueKind::ActionFailed);
	REQUIRE(script.seenRequests[0].issue.failure.has_value());
	CHECK(script.seenRequests[0].issue.failure->action == expectedAction);
	CHECK(script.seenRequests[0].issue.failure->filesystemError.category == expectedCategory);
	CHECK(entryAbsent(base % "/dest/a.bin"));
	CHECK(stagingFileCount(base % "/dest") == 0);
}

TEST_CASE("copy executor: a commit-stage failure leaves the old destination in place", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray oldContents{ "OLD DESTINATION" };
	writeTestFile(base % "/a.bin", patternedContents(4000));
	writeTestFile(base % "/dest.bin", oldContents);

	CFaultHookScope hooks;
	FailedAction expectedAction = FailedAction::WriteDestination;
	SECTION("flush") { hooks.forceNativeError(Point::StagedCopy_FlushStaging_Native, ioFailureCode); }
	SECTION("metadata application")
	{
		hooks.forceNativeError(Point::StagedCopy_ApplyMetadata_Native, accessDeniedCode);
		expectedAction = FailedAction::PreserveFileMetadata;
	}
#ifndef _WIN32
	SECTION("pre-publication close") { hooks.forceNativeError(Point::StagedCopy_CloseStaging_Native, ioFailureCode); }
#endif

	OperationScript script{ .decisions = { act(DecisionAction::Replace), act(DecisionAction::Skip) } };
	const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/dest.bin");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.skippedItems == 1);
	REQUIRE(script.seenPlans.size() == 1);
	CHECK(script.seenPlans[0][0].issue.kind == IssueKind::FileReplacement);
	REQUIRE(script.seenRequests.size() == 1);
	CHECK(script.seenRequests[0].issue.kind == IssueKind::ActionFailed); // The authorization does not answer the failure
	REQUIRE(script.seenRequests[0].issue.failure.has_value());
	CHECK(script.seenRequests[0].issue.failure->action == expectedAction);
	CHECK(readFileContents(base % "/dest.bin") == oldContents);
	CHECK(stagingFileCount(base) == 0);
	// An authorized replacement is one of the two cases the durability contract flushes for.
	CHECK(hooks.arrivalCount(Point::StagedCopy_FlushStaging_Native) == 1);
}

TEST_CASE("copy executor: a retry after a commit-stage failure leaves no staging behind", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray contents = patternedContents(4000);
	writeTestFile(base % "/a.bin", contents);
	writeTestFile(base % "/dest.bin", QByteArray{ "OLD" });

	// The failure point is past the whole transfer, so the abandoned attempt holds a fully staged file.
	CFaultHookScope hooks;
	hooks.forceNativeError(Point::StagedCopy_ApplyMetadata_Native, ioFailureCode);

	OperationScript script{ .decisions = { act(DecisionAction::Replace), act(DecisionAction::Retry) } };
	const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/dest.bin");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == 1);
	CHECK(readFileContents(base % "/dest.bin") == contents);
	CHECK(hooks.arrivalCount(Point::StagedCopy_CreateStaging_Native) == 2); // A genuinely new session
	CHECK(stagingFileCount(base) == 0);
	CHECK(script.seenPlans.size() == 1);    // The retry did not re-ask for replacement authorization
	CHECK(script.seenRequests.size() == 1); // The failure alone
}

#ifdef _WIN32
TEST_CASE("copy executor: authorized replacement publishes over a read-only destination without restaging", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	const QByteArray contents = patternedContents(1000);
	writeTestFile(base % "/source.bin", contents);
	writeTestFile(base % "/destination.bin", QByteArray{ "OLD" });
	setFileReadOnly(base % "/destination.bin", true);

	CFaultHookScope hooks;
	OperationScript script{ .decisions = { act(DecisionAction::Replace) } };
	const auto summary = runCopy(script, { base % "/source.bin" }, DestinationIntent::ExactEntry, base % "/destination.bin");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == 1);
	REQUIRE(script.seenPlans.size() == 1);
	CHECK(script.seenPlans[0][0].issue.kind == IssueKind::FileReplacement);
	CHECK(hooks.arrivalCount(Point::StagedCopy_CreateStaging_Native) == 1);
	CHECK(hooks.arrivalCount(Point::RenameEntry_Native) == 2);
	CHECK(readFileContents(base % "/source.bin") == contents);
	CHECK(readFileContents(base % "/destination.bin") == contents);
}
#endif

TEST_CASE("copy executor: Replace if different keeps a destination with the same contents", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray contents = patternedContents(5000);
	QByteArray lastByteChanged = contents;
	lastByteChanged.back() = static_cast<char>(lastByteChanged.back() ^ 1);
	REQUIRE(QDir{}.mkpath(base % "/src"));
	REQUIRE(QDir{}.mkpath(base % "/dest/src"));
	for (const char* name : { "/same.bin", "/changed.bin", "/resized.bin" })
		writeTestFile(base % "/src" % name, contents);
	writeTestFile(base % "/dest/src/same.bin", contents);
	writeTestFile(base % "/dest/src/changed.bin", lastByteChanged);
	writeTestFile(base % "/dest/src/resized.bin", QByteArray{ "OLD" });

	CFaultHookScope hooks;
	OperationScript script;
	script.answerPlan = planWideAnswer(PlanWideAnswer::ReplaceDifferent);

	SECTION("only the files that differ are copied")
	{
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.alreadySatisfiedItems == 1);
		CHECK(summary.skippedItems == 0);
		CHECK(summary.failedItems == 0);
		CHECK(summary.transferredBytes == 10000); // Compared bytes are not transferred ones
		CHECK(hooks.arrivalCount(Point::StagedCopy_CreateStaging_Native) == 2);
		for (const char* name : { "/same.bin", "/changed.bin", "/resized.bin" })
			CHECK(readFileContents(base % "/dest/src" % name) == contents);

		REQUIRE(!script.progress.empty());
		CHECK(script.progress.back().bytesProcessed == 15000);
		for (const ProgressSnapshot& snapshot : script.progress)
			CHECK(snapshot.bytesProcessed <= 15000);
	}

	SECTION("cancelling during the comparison leaves the file undecided")
	{
		script.cancelAtCheckpoint = [&script] {
			if (script.progress.empty() || !script.progress.back().currentEntry)
				return false;
			const ProgressSnapshot& latest = script.progress.back();
			return latest.currentEntry->name() == QLatin1String("same.bin") && latest.currentEntryBytesProcessed > 0;
		};
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Cancelled);
		CHECK(summary.alreadySatisfiedItems == 0);
		CHECK(readFileContents(base % "/dest/src/same.bin") == contents);
	}
}

TEST_CASE("copy executor: Replace if different un-counts the compared part of a file it then replaces", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	// Longer than the comparison's 8 MB block: the first block compares equal and is counted before the second one decides
	constexpr int size = 9 * 1024 * 1024;
	const QByteArray contents(size, 'a');
	writeTestFile(base % "/source.bin", contents);

	CFaultHookScope hooks;
	SECTION("the second block differs")
	{
		QByteArray lastByteChanged = contents;
		lastByteChanged.back() = 'b';
		writeTestFile(base % "/destination.bin", lastByteChanged);
	}
	SECTION("the second block cannot be read")
	{
		writeTestFile(base % "/destination.bin", contents);
		hooks.forceNativeError(Point::CompareContents_Read_Native, ioFailureCode, 1, 2); // Skips the first block of both files
	}

	OperationScript script{ .decisions = { act(DecisionAction::ReplaceIfDifferent) } };
	const auto summary = runCopy(script, { base % "/source.bin" }, DestinationIntent::ExactEntry, base % "/destination.bin");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == 1);
	CHECK(summary.alreadySatisfiedItems == 0);
	CHECK(summary.transferredBytes == static_cast<uint64_t>(size));
	CHECK(hooks.arrivalCount(Point::StagedCopy_CreateStaging_Native) == 1);
	CHECK(readFileContents(base % "/destination.bin") == contents);

	REQUIRE(!script.progress.empty());
	CHECK(script.progress.back().bytesProcessed == static_cast<uint64_t>(size));
	for (const ProgressSnapshot& snapshot : script.progress)
		CHECK(snapshot.bytesProcessed <= static_cast<uint64_t>(size));
}

TEST_CASE("copy executor: Replace if different replaces a destination not on this machine unread when its time differs", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	// The same contents: only the time rule replaces the destination
	const QByteArray contents = patternedContents(5000);
	writeTestFile(base % "/source.bin", contents);
	writeTestFile(base % "/destination.bin", contents);
	const auto sourceTimes = getEntryTimes(base % "/source.bin");
	REQUIRE(sourceTimes);

	CFaultHookScope hooks;
	thin_io::entry_times destinationTimes;
	destinationTimes.last_write = sourceTimes->last_write;
	bool replacedUnread = false;
	SECTION("not local and an hour older: replaced without a comparison")
	{
		hooks.forceNativeError(Point::ReplaceIfDifferent_DestinationNotLocal, ioFailureCode);
		destinationTimes.last_write.seconds -= 3600;
		replacedUnread = true;
	}
	SECTION("not local and a second newer: compared and kept")
	{
		hooks.forceNativeError(Point::ReplaceIfDifferent_DestinationNotLocal, ioFailureCode);
		destinationTimes.last_write.seconds += 1;
	}
	SECTION("local and an hour older: compared and kept")
	{
		destinationTimes.last_write.seconds -= 3600;
	}
	REQUIRE(setEntryTimes(base % "/destination.bin", destinationTimes));

	OperationScript script{ .decisions = { act(DecisionAction::ReplaceIfDifferent) } };
	const auto summary = runCopy(script, { base % "/source.bin" }, DestinationIntent::ExactEntry, base % "/destination.bin");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(hooks.arrivalCount(Point::ReplaceIfDifferent_DestinationNotLocal) == 1);
	CHECK(readFileContents(base % "/destination.bin") == contents);
	if (replacedUnread)
	{
		CHECK(summary.completedItems == 1);
		CHECK(summary.alreadySatisfiedItems == 0);
		CHECK(hooks.arrivalCount(Point::CompareContents_Read_Native) == 0);
		CHECK(hooks.arrivalCount(Point::StagedCopy_CreateStaging_Native) == 1);
	}
	else
	{
		CHECK(summary.alreadySatisfiedItems == 1);
		CHECK(hooks.arrivalCount(Point::CompareContents_Read_Native) > 0);
		CHECK(hooks.arrivalCount(Point::StagedCopy_CreateStaging_Native) == 0);
	}
}

TEST_CASE("copy executor: a retried publication does not push progress past the file size", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray contents = patternedContents(3000);
	writeTestFile(base % "/a.bin", contents);

	// The first publication fails after every chunk has been staged and counted; the abandoned attempt must
	// un-count its bytes so the retry's progress starts from zero rather than doubling.
	CFaultHookScope hooks;
	hooks.forceNativeError(Point::RenameEntry_Native, ioFailureCode);

	OperationScript script{ .decisions = { act(DecisionAction::Retry) } };
	const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/copied.bin", 512);

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == 1);
	CHECK(readFileContents(base % "/copied.bin") == contents);
	for (const ProgressSnapshot& snapshot : script.progress)
		CHECK(snapshot.bytesProcessed <= 3000); // No snapshot overshoots the single file's size
}

TEST_CASE("copy executor: a file colliding with an existing directory is a type mismatch", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	writeTestFile(base % "/a.bin", patternedContents(120));
	REQUIRE(QDir{}.mkpath(base % "/dest/a.bin")); // A directory occupies the incoming file's target name

	SECTION("skip leaves the directory intact")
	{
		OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.skippedItems == 1);
		REQUIRE(script.seenPlans.size() == 1);
		REQUIRE(script.seenPlans[0].size() == 1);
		CHECK(script.seenPlans[0][0].issue.kind == IssueKind::TypeMismatch);
		CHECK(!entryAbsent(base % "/dest/a.bin"));
	}

	SECTION("rename to a free name completes the copy")
	{
		OperationScript script{ .decisions = { Decision{ DecisionAction::Rename, DecisionScope::ThisItem, QStringLiteral("a_copy.bin") } } };
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 1);
		CHECK(readFileContents(base % "/dest/a_copy.bin") == patternedContents(120));
	}
}

TEST_CASE("copy executor: a collision appearing at publication re-enters resolution", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	const QByteArray contents = patternedContents(2000);
	writeTestFile(base % "/a.bin", contents);

	// The destination is absent at resolution but a racing writer creates it mid-transfer (once staging exists,
	// before publication). The executor must detect the proven fresh collision, re-resolve, and publish over it.
	OperationScript script{ .decisions = { act(DecisionAction::Replace) } };
	script.onCheckpoint = [&] {
		if (stagingFileCount(base) > 0 && entryAbsent(base % "/copied.bin"))
			writeTestFile(base % "/copied.bin", QByteArray{ "RACE" });
	};

	const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::ExactEntry, base % "/copied.bin", 256);

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == 1);
	REQUIRE(script.seenRequests.size() == 1); // No ActionFailed: the fresh collision re-resolves silently
	CHECK(script.seenRequests[0].issue.kind == IssueKind::FileReplacement);
	CHECK(readFileContents(base % "/copied.bin") == contents); // Published over the raced file
}

#ifndef _WIN32 // CopyFileEx keeps other programs from writing the source
TEST_CASE("copy executor: a source resized mid-transfer is copied at its captured size", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	const QByteArray contents = patternedContents(10'000);
	writeTestFile(base % "/a.bin", contents);
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	// The size the copy works to is captured at the start of the file, so the mutation has to land after
	// the transfer is underway: the checkpoint between two chunks is that point.
	bool sourceResized = false;
	OperationScript script;

	SECTION("growth past the captured size is not transferred")
	{
		script.onCheckpoint = [&] {
			if (sourceResized || stagingFileCount(base % "/dest") == 0)
				return;
			QFile source{ base % "/a.bin" };
			REQUIRE(source.open(QFile::Append));
			REQUIRE(source.write(QByteArray(5000, 'X')) == 5000);
			sourceResized = true;
		};

		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest", 256);

		CHECK(sourceResized);
		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 1);
		CHECK(summary.transferredBytes == 10'000);
		CHECK(script.seenRequests.empty());
		CHECK(readFileContents(base % "/dest/a.bin") == contents); // The appended tail is outside this copy
	}

	SECTION("truncation below the captured size fails the chunk that falls off the end")
	{
		script.decisions = { act(DecisionAction::Skip) };
		script.onCheckpoint = [&] {
			if (sourceResized || stagingFileCount(base % "/dest") == 0)
				return;
			REQUIRE(QFile{ base % "/a.bin" }.resize(2000));
			sourceResized = true;
		};

		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest", 256);

		CHECK(sourceResized);
		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.skippedItems == 1);
		REQUIRE(script.seenRequests.size() == 1);
		CHECK(script.seenRequests[0].issue.kind == IssueKind::ActionFailed);
		REQUIRE(script.seenRequests[0].issue.failure.has_value());
		CHECK(script.seenRequests[0].issue.failure->action == FailedAction::ReadSource);
		CHECK(entryAbsent(base % "/dest/a.bin")); // Nothing partial is ever published
		CHECK(stagingFileCount(base % "/dest") == 0);
	}
}
#endif

#ifdef _WIN32
TEST_CASE("copy executor: a directory raced into a Replace destination re-enters resolution", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	const QByteArray contents = patternedContents(2000);
	writeTestFile(base % "/source.bin", contents);
	writeTestFile(base % "/destination.bin", QByteArray{ "OLD" });

	CFaultHookScope hooks;
	hooks.armBarrier(Point::RenameEntry_Native);

	OperationScript script{ .decisions = {
		act(DecisionAction::Replace),
		Decision{ DecisionAction::Rename, DecisionScope::ThisItem, QStringLiteral("renamed.bin") } } };
	const auto request = makeTransferRequest(TransferKind::Copy, { base % "/source.bin" },
		DestinationIntent::ExactEntry, base % "/destination.bin");
	REQUIRE(request.has_value());
	auto context = makeScriptedContext(script, PrimaryProgressUnit::Bytes);
	CTransferExecutor executor{ context, 256 };

	OperationSummary summary;
	std::thread worker{ [&] { summary = executor.run(*request); } };

	REQUIRE(hooks.waitForBarrier(Point::RenameEntry_Native, std::chrono::milliseconds{ 5000 }));
	REQUIRE(QFile::remove(base % "/destination.bin"));
	REQUIRE(QDir{}.mkpath(base % "/destination.bin"));
	hooks.releaseBarrier(Point::RenameEntry_Native);
	worker.join();

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == 1);
	REQUIRE(script.seenPlans.size() == 1);
	CHECK(script.seenPlans[0][0].issue.kind == IssueKind::FileReplacement);
	REQUIRE(script.seenRequests.size() == 1); // The raced collision has no planned answer: a live prompt
	CHECK(script.seenRequests[0].issue.kind == IssueKind::TypeMismatch);
	REQUIRE(script.seenRequests[0].issue.destination.has_value());
	CHECK(script.seenRequests[0].issue.destination->kind == OperationEntryKind::Directory);
	CHECK(QFileInfo{ base % "/destination.bin" }.isDir());
	CHECK(readFileContents(base % "/renamed.bin") == contents);
}
#endif

TEST_CASE("copy executor: links are copied as links storing the same target", "[executor][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	if (symlinkCreationUnavailable(base))
		return;

	REQUIRE(QDir{}.mkpath(base % "/src"));
	writeTestFile(base % "/src/real.bin", patternedContents(400));
	writeTestFile(base % "/linktarget.bin", patternedContents(800));
	REQUIRE(createFileSymlink(base % "/linktarget.bin", base % "/src/absolute.bin"));
	REQUIRE(createFileSymlink(QStringLiteral("real.bin"), base % "/src/relative.bin"));
	REQUIRE(createFileSymlink(base % "/no-such-target", base % "/src/broken.bin"));
	REQUIRE(QDir{}.mkpath(base % "/dirtarget"));
	writeTestFile(base % "/dirtarget/inside.bin", patternedContents(900));
	REQUIRE(createDirectoryLink(base % "/dirtarget", base % "/src/dirlink"));
	REQUIRE(createDirectoryLink(base % "/src", base % "/src/uplink")); // A cycle, were it followed
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	OperationScript script;
	const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(script.seenRequests.empty());
	CHECK(script.seenPlans.empty());
	CHECK(summary.completedItems == 7); // src, real.bin and five links
	CHECK(summary.transferredBytes == 400); // A link streams nothing
	REQUIRE(!script.progress.empty());
	CHECK(script.progress.back().bytesTotal == uint64_t{ 400 });
	CHECK(script.progress.back().itemsTotal == size_t{ 7 });

	for (const char* name : { "absolute.bin", "relative.bin", "broken.bin", "dirlink", "uplink" })
	{
		CAPTURE(name);
		CHECK(isLinkKind(snapshotOf(base % "/dest/src/" % QLatin1String(name)).kind));
		CHECK(linkDefinitionOf(base % "/dest/src/" % QLatin1String(name)) == linkDefinitionOf(base % "/src/" % QLatin1String(name)));
	}
	CHECK(readFileContents(base % "/dest/src/absolute.bin") == patternedContents(800)); // The original target
	CHECK(readFileContents(base % "/dest/src/relative.bin") == patternedContents(400)); // Resolved next to the copy: dest/src/real.bin
	CHECK(readFileContents(base % "/dest/src/dirlink/inside.bin") == patternedContents(900));
	CHECK(readFileContents(base % "/linktarget.bin") == patternedContents(800));
}

TEST_CASE("copy executor: a selected link is copied as a link", "[executor][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	if (linksUnsupportedByFilesystem(base))
		return;

	REQUIRE(QDir{}.mkpath(base % "/target"));
	writeTestFile(base % "/target/inside.bin", patternedContents(300));
	REQUIRE(createDirectoryLink(base % "/target", base % "/dirlink"));

	OperationScript script;
	const auto summary = runCopy(script, { base % "/dirlink" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == 1);
	CHECK(summary.transferredBytes == 0);
	CHECK(snapshotOf(base % "/dest/dirlink").kind == OperationEntryKind::DirectoryLink);
	CHECK(linkDefinitionOf(base % "/dest/dirlink") == linkDefinitionOf(base % "/dirlink"));
	CHECK(readFileContents(base % "/dest/dirlink/inside.bin") == patternedContents(300));
}

TEST_CASE("copy executor: a link collides as a single entry", "[executor][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	if (linksUnsupportedByFilesystem(base))
		return;

	REQUIRE(QDir{}.mkpath(base % "/target"));
	REQUIRE(createDirectoryLink(base % "/target", base % "/link"));
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	SECTION("a directory in the way is a type mismatch, never merged into")
	{
		REQUIRE(QDir{}.mkpath(base % "/dest/link"));
		writeTestFile(base % "/dest/link/kept.bin", patternedContents(100));

		OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
		const auto summary = runCopy(script, { base % "/link" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.skippedItems == 1);
		REQUIRE(script.seenPlans.size() == 1);
		REQUIRE(script.seenPlans[0].size() == 1);
		CHECK(script.seenPlans[0][0].issue.kind == IssueKind::TypeMismatch);
		CHECK(snapshotOf(base % "/dest/link").kind == OperationEntryKind::Directory);
		CHECK(readFileContents(base % "/dest/link/kept.bin") == patternedContents(100));
	}

	SECTION("an existing file is replaced where the platform can publish a directory link over it")
	{
		writeTestFile(base % "/dest/link", patternedContents(100));

#ifdef _WIN32
		OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
#else
		OperationScript script{ .decisions = { act(DecisionAction::Replace) } };
#endif
		const auto summary = runCopy(script, { base % "/link" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		REQUIRE(script.seenPlans.size() == 1);
		REQUIRE(script.seenPlans[0].size() == 1);
#ifdef _WIN32
		// A directory link is a directory entry on Windows: it cannot replace a file
		CHECK(script.seenPlans[0][0].issue.kind == IssueKind::TypeMismatch);
		CHECK(snapshotOf(base % "/dest/link").kind == OperationEntryKind::RegularFile);
#else
		CHECK(script.seenPlans[0][0].issue.kind == IssueKind::FileReplacement);
		CHECK(linkDefinitionOf(base % "/dest/link") == linkDefinitionOf(base % "/link"));
#endif
	}
}

TEST_CASE("copy executor: links the destination cannot hold are asked about once", "[executor][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	if (linksUnsupportedByFilesystem(base))
		return;

	REQUIRE(QDir{}.mkpath(base % "/src"));
	writeTestFile(base % "/src/real.bin", patternedContents(400));
	REQUIRE(QDir{}.mkpath(base % "/dirtarget"));
	writeTestFile(base % "/dirtarget/inside.bin", patternedContents(900));
	REQUIRE(createDirectoryLink(base % "/dirtarget", base % "/src/first"));
	REQUIRE(createDirectoryLink(base % "/dirtarget", base % "/src/second"));
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	// The probe link fails as on FAT; both links are of one type, so one probe stands for both
	CFaultHookScope hooks;
	hooks.forceNativeError(Point::CreateLink_Native, linksUnsupportedCode);

	OperationScript script;
	const auto checkTheOneQuestion = [&] {
		REQUIRE(script.seenRequests.size() == 1);
		const DecisionRequest& request = script.seenRequests[0];
		CHECK(request.issue.kind == IssueKind::LinksUnsupported);
		CHECK(request.allowedActions == AllowedActions{ DecisionAction::CopyLinkTargets, DecisionAction::Skip, DecisionAction::Cancel });
		CHECK(!remainingMatchingScopeOffered(request)); // No answer is remembered: one question covers every such link
		CHECK(fileOperationCancelConsequencesText(request).isEmpty()); // Nothing is published yet
		REQUIRE(request.issue.failure.has_value());
		CHECK(request.issue.failure->action == FailedAction::CreateLink);
		CHECK(request.issue.failure->filesystemError.category == FileErrorCategory::Unsupported);
		CHECK(hooks.arrivalCount(Point::CreateLink_Native) == 1); // Only the probe: no link was attempted
	};

	SECTION("skipping leaves the links out and copies everything else")
	{
		script.decisions = { act(DecisionAction::Skip) };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		checkTheOneQuestion();
		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.skippedItems == 2);
		CHECK(readFileContents(base % "/dest/src/real.bin") == patternedContents(400));
		CHECK(entryAbsent(base % "/dest/src/first"));
		CHECK(entryAbsent(base % "/dest/src/second"));
	}

	SECTION("copying what they point to materializes the links")
	{
		script.decisions = { act(DecisionAction::CopyLinkTargets) };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		checkTheOneQuestion();
		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(snapshotOf(base % "/dest/src/first").kind == OperationEntryKind::Directory);
		CHECK(readFileContents(base % "/dest/src/first/inside.bin") == patternedContents(900));
		CHECK(readFileContents(base % "/dest/src/second/inside.bin") == patternedContents(900));
		CHECK(summary.transferredBytes == 400 + 2 * 900);
	}

	SECTION("cancelling copies nothing")
	{
		script.decisions = { act(DecisionAction::Cancel) };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		checkTheOneQuestion();
		CHECK(summary.status == CompletionStatus::Cancelled);
		CHECK(entryAbsent(base % "/dest/src"));
	}
}

TEST_CASE("copy executor: a link that fails to be created is asked about as a failure", "[executor][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	if (linksUnsupportedByFilesystem(base))
		return;

	REQUIRE(QDir{}.mkpath(base % "/src"));
	REQUIRE(QDir{}.mkpath(base % "/dirtarget"));
	REQUIRE(createDirectoryLink(base % "/dirtarget", base % "/src/dirlink"));
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	CFaultHookScope hooks;
	hooks.forceNativeError(Point::CreateLink_Native, ioFailureCode, 1, 1); // The probe passes, the copy fails

	OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
	const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.skippedItems == 1);
	REQUIRE(script.seenRequests.size() == 1);
	CHECK(script.seenRequests[0].issue.kind == IssueKind::ActionFailed);
	REQUIRE(script.seenRequests[0].issue.failure.has_value());
	CHECK(script.seenRequests[0].issue.failure->action == FailedAction::CreateLink);
	CHECK(entryAbsent(base % "/dest/src/dirlink"));
	CHECK(QDir{ base % "/dest/src" }.entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System).isEmpty()); // No temporary link left
}

TEST_CASE("copy executor: a copied link keeps its own times", "[executor][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	if (linksUnsupportedByFilesystem(base))
		return;

	REQUIRE(QDir{}.mkpath(base % "/target"));
	REQUIRE(createDirectoryLink(base % "/target", base % "/link"));
	REQUIRE(setEntryTimes(base % "/target", thin_io::entry_times{ .last_write = thin_io::timestamp{ .seconds = 1'300'000'000 } }));
	REQUIRE(setEntryTimes(base % "/link", thin_io::entry_times{ .last_write = thin_io::timestamp{ .seconds = 1'500'000'000 } }, thin_io::link_behavior::do_not_follow));
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	SECTION("the link's own last-write time, not its target's")
	{
		OperationScript script;
		const auto summary = runCopy(script, { base % "/link" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.warningCount == 0);
		CHECK(linkOwnTimes(base % "/dest/link").last_write.seconds == 1'500'000'000);
		CHECK(entryLastWriteSeconds(base % "/target") == 1'300'000'000);
	}

	SECTION("a failure to apply them is a warning, and the link is still copied")
	{
		CFaultHookScope hooks;
		hooks.forceNativeError(Point::ApplyLinkMetadata_Native, ioFailureCode);

		OperationScript script;
		const auto summary = runCopy(script, { base % "/link" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 1);
		CHECK(summary.warningCount == 1);
		REQUIRE(summary.representativeWarnings.size() == 1);
		CHECK(summary.representativeWarnings[0].failure.action == FailedAction::PreserveLinkMetadata);
		CHECK(linkDefinitionOf(base % "/dest/link") == linkDefinitionOf(base % "/link"));
	}
}

TEST_CASE("copy executor with CopyTargets: links materialize", "[executor][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	if (symlinkCreationUnavailable(base))
		return;

	REQUIRE(QDir{}.mkpath(base % "/src"));
	writeTestFile(base % "/src/real.bin", patternedContents(400));
	writeTestFile(base % "/linktarget.bin", patternedContents(800));
	REQUIRE(createFileSymlink(base % "/linktarget.bin", base % "/src/filelink.bin"));
	REQUIRE(QDir{}.mkpath(base % "/dirtarget"));
	writeTestFile(base % "/dirtarget/inside.bin", patternedContents(900));
	REQUIRE(createDirectoryLink(base % "/dirtarget", base % "/src/dirlink"));
#ifdef _WIN32
	// A listed child is classified from the reparse tag the directory listing carries, not from a separate
	// inspection, and the junction above cannot reach the symlink tag through that path.
	REQUIRE(createDirectorySymlink(base % "/dirtarget", base % "/src/dirsymlink"));
#endif
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	OperationScript script;
	const auto summary = runCopyOfLinkTargets(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(script.seenRequests.empty());

	CHECK(readFileContents(base % "/dest/src/real.bin") == patternedContents(400));
	CHECK(readFileContents(base % "/dest/src/filelink.bin") == patternedContents(800)); // Materialized target content
	CHECK(snapshotOf(base % "/dest/src/filelink.bin").kind == OperationEntryKind::RegularFile);
	CHECK(readFileContents(base % "/dest/src/dirlink/inside.bin") == patternedContents(900)); // Materialized directory
	CHECK(snapshotOf(base % "/dest/src/dirlink").kind == OperationEntryKind::Directory);
#ifdef _WIN32
	CHECK(readFileContents(base % "/dest/src/dirsymlink/inside.bin") == patternedContents(900));
	CHECK(snapshotOf(base % "/dest/src/dirsymlink").kind == OperationEntryKind::Directory);
#endif
}

#ifndef _WIN32
TEST_CASE("copy executor: an Other entry is skippable", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	if (specialFilesUnsupportedByFilesystem(base))
		return;

	REQUIRE(QDir{}.mkpath(base % "/src"));
	writeTestFile(base % "/src/real.bin", patternedContents(400));
	REQUIRE(::mkfifo(QFile::encodeName(base % "/src/pipe").constData(), 0644) == 0);
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
	const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.skippedItems == 1);
	CHECK(script.seenRequests.empty());
	REQUIRE(script.seenPlans.size() == 1);
	REQUIRE(script.seenPlans[0].size() == 1);
	CHECK(script.seenPlans[0][0].issue.kind == IssueKind::UnsupportedEntry);

	CHECK(readFileContents(base % "/dest/src/real.bin") == patternedContents(400));
	CHECK(!QFileInfo{ base % "/dest/src/pipe" }.exists());
}
#endif

TEST_CASE("copy executor with CopyTargets: a cycle-terminated directory link materializes as an empty directory", "[executor][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src/sub"));
	writeTestFile(base % "/src/a.bin", patternedContents(100));

	if (linksUnsupportedByFilesystem(base))
		return;

	REQUIRE(createDirectoryLink(base % "/src", base % "/src/sub/uplink"));
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	OperationScript script;
	const auto summary = runCopyOfLinkTargets(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(readFileContents(base % "/dest/src/a.bin") == patternedContents(100));
	CHECK(QFileInfo{ base % "/dest/src/sub/uplink" }.isDir());
	CHECK(QDir{ base % "/dest/src/sub/uplink" }.isEmpty()); // The accepted cycle-termination edge
}

TEST_CASE("copy executor: directory timestamps are preserved for created directories only", "[executor][metadata]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src/sub"));
	writeTestFile(base % "/src/sub/x.bin", patternedContents(100));
	REQUIRE(setEntryTimes(base % "/src/sub", { .creation = {}, .last_access = {}, .last_write = thin_io::timestamp{ .seconds = 1'510'000'000 } }));
	REQUIRE(setEntryTimes(base % "/src", { .creation = {}, .last_access = {}, .last_write = thin_io::timestamp{ .seconds = 1'500'000'000 } }));

	SECTION("created directories are stamped post-order")
	{
		REQUIRE(QDir{}.mkpath(base % "/dest"));

		OperationScript script;
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.warningCount == 0);
		CHECK(entryLastWriteSeconds(base % "/dest/src") == 1'500'000'000); // Survived the child mutations: post-order
		CHECK(entryLastWriteSeconds(base % "/dest/src/sub") == 1'510'000'000);
	}

	SECTION("a pre-existing merge directory is not stamped, its created descendants are")
	{
		REQUIRE(QDir{}.mkpath(base % "/dest/src"));

		OperationScript script{ .decisions = { act(DecisionAction::Merge) } };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		// The merge target's mtime moves with the filesystem's own child-creation updates, but the
		// operation must not have stamped the source's time onto it.
		CHECK(entryLastWriteSeconds(base % "/dest/src") != 1'500'000'000);
		CHECK(entryLastWriteSeconds(base % "/dest/src/sub") == 1'510'000'000); // Created under the merge: stamped
	}

	SECTION("a timestamp application failure is a bounded warning, not a failure")
	{
		REQUIRE(QDir{}.mkpath(base % "/dest"));

		CFaultHookScope hooks;
		hooks.forceNativeError(Point::ApplyDirectoryTimes_Native, accessDeniedCode);

		OperationScript script;
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.warningCount == 1);
		REQUIRE(summary.representativeWarnings.size() == 1);
		CHECK(summary.representativeWarnings[0].failure.action == FailedAction::PreserveDirectoryTimestamps);
		CHECK(summary.failedItems == 0);
		CHECK(readFileContents(base % "/dest/src/sub/x.bin") == patternedContents(100)); // Contents intact
	}
}

TEST_CASE("copy executor: warnings beyond the representative cap keep an exact count", "[executor][metadata]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	// One timestamp warning per created directory; 17 exceeds the 16-representative retention cap.
	QStringList sources;
	for (int i = 1; i <= 17; ++i)
	{
		const QString dir = base % "/src" % QString::number(i);
		REQUIRE(QDir{}.mkpath(dir));
		sources.push_back(dir);
	}
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	CFaultHookScope hooks;
	hooks.forceNativeError(Point::ApplyDirectoryTimes_Native, accessDeniedCode, 17);

	OperationScript script;
	const auto summary = runCopy(script, sources, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == 17);
	CHECK(summary.failedItems == 0);
	CHECK(summary.warningCount == 17);
	REQUIRE(summary.representativeWarnings.size() == 16);
	for (const auto& warning : summary.representativeWarnings)
		CHECK(warning.failure.action == FailedAction::PreserveDirectoryTimestamps);
	CHECK(script.seenRequests.empty()); // Warnings never await a decision
}

TEST_CASE("copy executor: a failed staging cleanup is a warning and not a failure", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	writeTestFile(base % "/a.bin", patternedContents(500));
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	CFaultHookScope hooks;
	FailedAction expectedPrimaryAction = FailedAction::PreserveFileMetadata;
	FileErrorCategory expectedPrimaryCategory = FileErrorCategory::IoFailure;
	SECTION("after the transfer")
	{
		hooks.forceNativeError(Point::StagedCopy_ApplyMetadata_Native, ioFailureCode);
	}
#ifndef _WIN32 // CopyFileEx itself removes the file of a failed transfer
	SECTION("during the transfer")
	{
		hooks.forceNativeError(Point::StagedCopy_WriteStaging_Native, ioFailureCode);
		expectedPrimaryAction = FailedAction::WriteDestination;
	}
	SECTION("while staging begins")
	{
		hooks.forceNativeError(Point::StagedCopy_ResizeStaging_Native, accessDeniedCode);
		expectedPrimaryAction = FailedAction::PrepareStagingFile;
		expectedPrimaryCategory = FileErrorCategory::PermissionDenied;
	}
#endif
	// Not a PermissionDenied-class code: that one the cleanup remediates (make writable, retry) and succeeds.
	hooks.forceNativeError(Point::StagedCopy_RemoveStaging_Native, ioFailureCode);

	OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
	const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.skippedItems == 1);
	CHECK(summary.failedItems == 0);
	CHECK(summary.warningCount == 1);
	REQUIRE(summary.representativeWarnings.size() == 1);
	CHECK(summary.representativeWarnings[0].failure.action == FailedAction::CleanupStaging);

	REQUIRE(script.seenRequests.size() == 1); // Only the primary failure asked; the cleanup failure never does
	CHECK(script.seenRequests[0].issue.kind == IssueKind::ActionFailed);
	REQUIRE(script.seenRequests[0].issue.failure.has_value());
	CHECK(script.seenRequests[0].issue.failure->action == expectedPrimaryAction);
	CHECK(script.seenRequests[0].issue.failure->filesystemError.category == expectedPrimaryCategory);
	CHECK(stagingFileCount(base % "/dest") == 1); // The staging file the failed cleanup left behind
}

TEST_CASE("copy executor: a missing source root prompts and skips", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
	const auto summary = runCopy(script, { base % "/ghost.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.skippedItems == 1);
	CHECK(summary.completedItems == 0);

	REQUIRE(script.seenRequests.size() == 1);
	CHECK(script.seenRequests[0].issue.kind == IssueKind::ActionFailed);
	CHECK(script.seenRequests[0].issue.source.kind == OperationEntryKind::Unknown);
	REQUIRE(script.seenRequests[0].issue.failure.has_value());
	CHECK(script.seenRequests[0].issue.failure->action == FailedAction::InspectSource);
	CHECK(script.seenRequests[0].issue.failure->filesystemError.category == FileErrorCategory::NotFound);
}

TEST_CASE("copy executor: skipping a scanned directory counts its whole subtree", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src/A/C"));
	writeTestFile(base % "/src/A/b.bin", patternedContents(100));
	writeTestFile(base % "/src/A/C/d.bin", patternedContents(200));
	REQUIRE(QDir{}.mkpath(base % "/dest/src"));
	writeTestFile(base % "/dest/src/A", patternedContents(10)); // A file occupying the incoming directory's name

	OperationScript script{ .decisions = { act(DecisionAction::Merge), act(DecisionAction::Skip) } };
	const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.completedItems == 1); // The merged root directory
	CHECK(summary.skippedItems == 4); // A, b.bin, C, d.bin - the whole scanned subtree, not one item

	CHECK(script.seenRequests.empty());
	REQUIRE(script.seenPlans.size() == 1);
	REQUIRE(script.seenPlans[0].size() == 2);
	CHECK(script.seenPlans[0][0].issue.kind == IssueKind::RootDirectoryMerge);
	CHECK(script.seenPlans[0][1].issue.kind == IssueKind::TypeMismatch);
	CHECK(readFileContents(base % "/dest/src/A") == patternedContents(10)); // The occupying file is untouched
	CHECK(readFileContents(base % "/src/A/C/d.bin") == patternedContents(200));
}

TEST_CASE("copy executor: cancellation", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src"));
	writeTestFile(base % "/src/one.bin", patternedContents(1000));
	writeTestFile(base % "/src/two.bin", patternedContents(1000));
	REQUIRE(setEntryTimes(base % "/src", { .creation = {}, .last_access = {}, .last_write = thin_io::timestamp{ .seconds = 1'500'000'000 } }));

	SECTION("a checkpoint cancellation ends the job as Cancelled with no staging leftovers")
	{
		REQUIRE(QDir{}.mkpath(base % "/dest"));

		OperationScript script;
		// Cancel at the first checkpoint at which a staged transfer is underway; the abort must leave
		// no staging leftovers behind.
		script.cancelAtCheckpoint = [&] { return stagingFileCount(base % "/dest/src") > 0; };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Cancelled);
		CHECK(stagingFileCount(base % "/dest") == 0);
		CHECK(stagingFileCount(base % "/dest/src") == 0);
	}

	SECTION("cancellation during the final write prevents publication")
	{
		REQUIRE(QDir{}.mkpath(base % "/dest"));

		CFaultHookScope hooks;
		hooks.armBarrier(Point::StagedCopy_WriteStaging_Native);

		std::atomic_bool cancellationRequested = false;
		OperationScript script;
		script.cancelAtCheckpoint = [&] { return cancellationRequested.load(); };
		const auto request = makeTransferRequest(TransferKind::Copy, { base % "/src/one.bin" },
			DestinationIntent::ExactEntry, base % "/dest/one.bin");
		REQUIRE(request.has_value());
		auto context = makeScriptedContext(script, PrimaryProgressUnit::Bytes);
		CTransferExecutor executor{ context, defaultTransferChunkSize };

		OperationSummary summary;
		std::thread worker{ [&] { summary = executor.run(*request); } };

		REQUIRE(hooks.waitForBarrier(Point::StagedCopy_WriteStaging_Native, std::chrono::milliseconds{ 5000 }));
		cancellationRequested.store(true);
		hooks.releaseBarrier(Point::StagedCopy_WriteStaging_Native);
		worker.join();

		CHECK(summary.status == CompletionStatus::Cancelled);
		CHECK(summary.completedItems == 0);
		CHECK(!entryAbsent(base % "/src/one.bin"));
		CHECK(entryAbsent(base % "/dest/one.bin"));
		CHECK(stagingFileCount(base % "/dest") == 0);
	}

	SECTION("cancellation during a child suppresses the created parent's timestamp finalization")
	{
		REQUIRE(QDir{}.mkpath(base % "/dest"));

		// Cancel at the first checkpoint after the destination directory exists: its children are then
		// still unprocessed, and the created directory must not be stamped with the source time.
		OperationScript script;
		script.cancelAtCheckpoint = [&] { return QFileInfo{ base % "/dest/src" }.isDir(); };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Cancelled);
		REQUIRE(QFileInfo{ base % "/dest/src" }.isDir()); // The directory was created before the cancellation...
		CHECK(entryLastWriteSeconds(base % "/dest/src") != 1'500'000'000); // ...but was not stamped with the source time
	}
}

TEST_CASE("copy executor: progress across scanning and working", "[executor]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/srcA"));
	writeTestFile(base % "/srcA/a.bin", patternedContents(multiPortionFileSize));
	REQUIRE(QDir{}.mkpath(base % "/srcB"));
	writeTestFile(base % "/srcB/b.bin", patternedContents(1000));
	REQUIRE(QDir{}.mkpath(base % "/dest"));

	OperationScript script;
	const auto summary = runCopy(script, { base % "/srcA", base % "/srcB" }, DestinationIntent::IntoDirectory, base % "/dest");
	REQUIRE(summary.status == CompletionStatus::Completed);

	// Scanning and working alternate; find the last scanning stretch (root B's).
	size_t lastScanningIndex = 0;
	bool sawScanning = false;
	for (size_t i = 0; i < script.progress.size(); ++i)
	{
		if (script.progress[i].phase == OperationPhase::Scanning)
		{
			lastScanningIndex = i;
			sawScanning = true;
		}
	}
	REQUIRE(sawScanning);
	REQUIRE(lastScanningIndex + 1 < script.progress.size());

	// Aggregate totals stay absent until every root's manifest is known, then become exact.
	for (size_t i = 0; i < lastScanningIndex; ++i)
		CHECK(!script.progress[i].bytesTotal.has_value());
	const ProgressSnapshot& finalSnapshot = script.progress.back();
	REQUIRE(finalSnapshot.bytesTotal.has_value());
	CHECK(*finalSnapshot.bytesTotal == multiPortionFileSize + 1000);
	CHECK(finalSnapshot.bytesProcessed == multiPortionFileSize + 1000);
	CHECK(finalSnapshot.phase == OperationPhase::Working);

	// The multi-portion file advanced its per-entry counter through intermediate snapshots.
	bool sawPartialEntryProgress = false;
	for (const ProgressSnapshot& snapshot : script.progress)
	{
		if (snapshot.phase == OperationPhase::Working && snapshot.currentEntryBytesProcessed > 0
			&& snapshot.currentEntryBytesTotal && snapshot.currentEntryBytesProcessed < *snapshot.currentEntryBytesTotal)
		{
			sawPartialEntryProgress = true;
			break;
		}
	}
	CHECK(sawPartialEntryProgress);
}
