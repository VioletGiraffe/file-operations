// Up-front conflict planning: the plan's contents, the re-plan rounds renames cause, and how execution applies the
// planned answers to what it finds.

#include "fileoperations/ctransferexecutor.h"
#include "fileoperations/coperationexecutioncontext.h"
#include "fileoperations/operationtesthooks.h"

#include "fileoperationtesthelpers.h"


// Submodule includes
#include "compiler/compiler_warnings_control.h"


DISABLE_COMPILER_WARNINGS
#include <QTemporaryDir>
RESTORE_COMPILER_WARNINGS

#ifndef _WIN32
#include <errno.h>
#endif

using OperationTestHooks::CFaultHookScope;
using OperationTestHooks::Point;

namespace
{

#ifdef _WIN32
constexpr NativeErrorCode crossDeviceCode = ERROR_NOT_SAME_DEVICE;
#else
constexpr NativeErrorCode crossDeviceCode = EXDEV;
#endif

Decision renameTo(const QString& newName)
{
	return Decision{ DecisionAction::Rename, DecisionScope::ThisItem, newName };
}

} // namespace

TEST_CASE("conflict planning: plannable actions", "[planning]")
{
	using enum DecisionAction;
	CHECK(plannableActionsFor(IssueKind::FileReplacement) == AllowedActions{ Replace, ReplaceIfDifferent, Rename, Skip });
	CHECK(plannableActionsFor(IssueKind::RootDirectoryMerge) == AllowedActions{ Merge, Rename, Skip });
	CHECK(plannableActionsFor(IssueKind::TypeMismatch) == AllowedActions{ Rename, Skip });
	CHECK(plannableActionsFor(IssueKind::ActionFailed) == AllowedActions{ Skip });
	CHECK(plannableActionsFor(IssueKind::ReadOnlySourceRemoval) == AllowedActions{ MakeWritable, Skip });
	CHECK(plannableActionsFor(IssueKind::UnsupportedEntry) == AllowedActions{ Skip });
}

TEST_CASE("conflict planning: a planned answer applies to the same situation only", "[planning]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	writeTestFile(base % "/a.bin", patternedContents(300));
	REQUIRE(QDir{}.mkpath(base % "/dest"));
	writeTestFile(base % "/dest/a.bin", QByteArray{ "OLD" });

	OperationScript script;

	SECTION("the row carries both entries and their times")
	{
		// An old destination time keeps the two sides distinct: swapped times fail the checks.
		REQUIRE(setEntryTimes(base % "/dest/a.bin", { .creation = {}, .last_access = {}, .last_write = thin_io::timestamp{ .seconds = 1'500'000'000 } }));
		// The replace overwrites the destination, so its expected time is read before the run.
		const int64_t sourceSeconds = entryLastWriteSeconds(base % "/a.bin");
		const int64_t destinationSeconds = entryLastWriteSeconds(base % "/dest/a.bin");

		script.decisions = { act(DecisionAction::Replace) };
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		REQUIRE(script.seenPlans.size() == 1);
		REQUIRE(script.seenPlans[0].size() == 1);
		const PlannedConflict& row = script.seenPlans[0][0];
		CHECK(row.issue.kind == IssueKind::FileReplacement);
		CHECK(row.issue.source.path == ep(base % "/a.bin"));
		REQUIRE(row.issue.destination.has_value());
		CHECK(row.issue.destination->path == ep(base % "/dest/a.bin"));
		CHECK(row.sourceLastWrite.seconds == sourceSeconds);
		CHECK(row.destinationLastWrite.seconds == destinationSeconds);
		CHECK(!row.resolution.has_value());
		CHECK(!row.renameTargetTakenByAnotherItem);
		CHECK(readFileContents(base % "/dest/a.bin") == patternedContents(300));
	}

	SECTION("a destination gone by execution time is copied without a question")
	{
		script.answerPlan = [&](const ConflictPlan&) {
			REQUIRE(QFile::remove(base % "/dest/a.bin"));
			return ConflictResolutions{ act(DecisionAction::Skip) };
		};
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 1);
		CHECK(summary.skippedItems == 0);
		CHECK(script.seenRequests.empty());
		CHECK(readFileContents(base % "/dest/a.bin") == patternedContents(300));
	}

	SECTION("a collision of another kind by execution time prompts live")
	{
		script.answerPlan = [&](const ConflictPlan&) {
			REQUIRE(QFile::remove(base % "/dest/a.bin"));
			REQUIRE(QDir{}.mkpath(base % "/dest/a.bin"));
			return ConflictResolutions{ act(DecisionAction::Replace) };
		};
		script.decisions = { act(DecisionAction::Skip) };
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.skippedItems == 1);
		REQUIRE(script.seenRequests.size() == 1);
		CHECK(script.seenRequests[0].issue.kind == IssueKind::TypeMismatch);
		CHECK(QFileInfo{ base % "/dest/a.bin" }.isDir());
	}

	SECTION("cancelling at the plan writes nothing")
	{
		script.cancelInsteadOfAnswering = true;
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Cancelled);
		CHECK(summary.completedItems == 0);
		CHECK(script.seenPlans.size() == 1);
		CHECK(readFileContents(base % "/dest/a.bin") == QByteArray{ "OLD" });
	}
}

TEST_CASE("conflict planning: a rename is re-planned", "[planning]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	writeTestFile(base % "/a.bin", patternedContents(300));
	REQUIRE(QDir{}.mkpath(base % "/dest"));
	writeTestFile(base % "/dest/a.bin", QByteArray{ "OLD A" });

	OperationScript script;

	SECTION("a rename onto a free name needs no second round")
	{
		script.decisions = { renameTo(QStringLiteral("free.bin")) };
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 1);
		CHECK(script.seenPlans.size() == 1); // The re-plan found nothing new, so nothing was presented again
		CHECK(script.seenRequests.empty());
		CHECK(readFileContents(base % "/dest/free.bin") == patternedContents(300));
		CHECK(readFileContents(base % "/dest/a.bin") == QByteArray{ "OLD A" });
	}

	SECTION("a rename onto an occupied name is a second row for the same source, and both answers apply in order")
	{
		writeTestFile(base % "/dest/b.bin", QByteArray{ "OLD B" });

		script.decisions = { renameTo(QStringLiteral("b.bin")), act(DecisionAction::Replace) };
		const auto summary = runCopy(script, { base % "/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 1);
		REQUIRE(script.seenPlans.size() == 2);
		REQUIRE(script.seenPlans[1].size() == 2);
		REQUIRE(script.seenPlans[1][0].resolution.has_value());
		CHECK(script.seenPlans[1][0].resolution->action == DecisionAction::Rename);
		CHECK(!script.seenPlans[1][1].resolution.has_value());
		CHECK(script.seenPlans[1][1].issue.kind == IssueKind::FileReplacement);
		CHECK(script.seenPlans[1][1].issue.source.path == ep(base % "/a.bin"));
		REQUIRE(script.seenPlans[1][1].issue.destination.has_value());
		CHECK(script.seenPlans[1][1].issue.destination->path == ep(base % "/dest/b.bin"));
		CHECK(script.seenRequests.empty());
		CHECK(readFileContents(base % "/dest/b.bin") == patternedContents(300));
		CHECK(readFileContents(base % "/dest/a.bin") == QByteArray{ "OLD A" });
	}

	SECTION("a renamed root drops the rows planned under its assumed merge")
	{
		REQUIRE(QDir{}.mkpath(base % "/src"));
		writeTestFile(base % "/src/c.bin", patternedContents(100));
		REQUIRE(QDir{}.mkpath(base % "/dest/src"));
		writeTestFile(base % "/dest/src/c.bin", QByteArray{ "OLD C" });

		script.answerPlan = [&](const ConflictPlan& plan) {
			REQUIRE(plan.size() == 2); // The root merge, and c.bin under the assumed merge
			CHECK(plan[0].issue.kind == IssueKind::RootDirectoryMerge);
			CHECK(plan[1].issue.kind == IssueKind::FileReplacement);
			return ConflictResolutions{ renameTo(QStringLiteral("src2")), act(DecisionAction::Replace) };
		};
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 2);
		CHECK(script.seenPlans.size() == 1); // Nothing below the fresh destination collides, so the re-plan presents nothing
		CHECK(readFileContents(base % "/dest/src2/c.bin") == patternedContents(100));
		CHECK(readFileContents(base % "/dest/src/c.bin") == QByteArray{ "OLD C" });
	}
}

TEST_CASE("conflict planning: an answer applies to the destination it was given for only", "[planning]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src"));
	writeTestFile(base % "/src/a.bin", patternedContents(100));
	REQUIRE(QDir{}.mkpath(base % "/dest/src"));
	writeTestFile(base % "/dest/src/a.bin", QByteArray{ "OLD SRC" });
	REQUIRE(QDir{}.mkpath(base % "/dest/src2"));
	writeTestFile(base % "/dest/src2/a.bin", QByteArray{ "OLD SRC2" });

	OperationScript script;

	SECTION("the root is merged after all: the answer for the renamed root's file does not replace the original one's")
	{
		script.answerPlan = [&](const ConflictPlan& plan) {
			REQUIRE(script.seenPlans.size() <= 2); // An answer that is never accepted would be asked for endlessly
			if (script.seenPlans.size() == 1)
			{
				REQUIRE(plan.size() == 2);
				return ConflictResolutions{ renameTo(QStringLiteral("src2")), std::nullopt };
			}

			REQUIRE(plan.size() == 3);
			REQUIRE(plan[2].issue.destination.has_value());
			CHECK(plan[2].issue.destination->path == ep(base % "/dest/src2/a.bin"));
			return ConflictResolutions{ act(DecisionAction::Merge), act(DecisionAction::Merge), act(DecisionAction::Replace) };
		};
		script.decisions = { act(DecisionAction::Skip) }; // The live prompt's answer
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(script.seenPlans.size() == 2);
		CHECK(readFileContents(base % "/dest/src/a.bin") == QByteArray{ "OLD SRC" });
		CHECK(readFileContents(base % "/dest/src2/a.bin") == QByteArray{ "OLD SRC2" });
		REQUIRE(script.seenRequests.size() == 1);
		REQUIRE(script.seenRequests[0].issue.destination.has_value());
		CHECK(script.seenRequests[0].issue.destination->path == ep(base % "/dest/src/a.bin"));
	}

	SECTION("a file selected apart from its folder: its answer does not go to the copy inside the renamed folder")
	{
		writeTestFile(base % "/dest/a.bin", QByteArray{ "OLD APART" });

		script.answerPlan = [&](const ConflictPlan& plan) {
			REQUIRE(script.seenPlans.size() <= 2); // An answer that is never accepted would be asked for endlessly
			if (script.seenPlans.size() == 1)
			{
				REQUIRE(plan.size() == 3);
				return ConflictResolutions{ renameTo(QStringLiteral("src2")), std::nullopt, act(DecisionAction::Replace) };
			}

			REQUIRE(plan.size() == 4);
			REQUIRE(plan[2].issue.destination.has_value());
			CHECK(plan[2].issue.destination->path == ep(base % "/dest/src2/a.bin"));
			CHECK(!plan[2].resolution.has_value());
			REQUIRE(plan[3].issue.destination.has_value());
			CHECK(plan[3].issue.destination->path == ep(base % "/dest/a.bin"));
			CHECK(plan[3].resolution.has_value());
			return ConflictResolutions{ plan[0].resolution, act(DecisionAction::Merge), act(DecisionAction::Skip), plan[3].resolution };
		};
		const auto summary = runCopy(script, { base % "/src", base % "/src/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(script.seenPlans.size() == 2);
		CHECK(script.seenRequests.empty());
		CHECK(readFileContents(base % "/dest/src/a.bin") == QByteArray{ "OLD SRC" });
		CHECK(readFileContents(base % "/dest/src2/a.bin") == QByteArray{ "OLD SRC2" });
		CHECK(readFileContents(base % "/dest/a.bin") == patternedContents(100));
	}
}

TEST_CASE("conflict planning: a rename onto a name another item takes is refused", "[planning]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src"));
	writeTestFile(base % "/src/a.bin", patternedContents(100));
	writeTestFile(base % "/src/b.bin", patternedContents(200));
	REQUIRE(QDir{}.mkpath(base % "/dest/src"));
	writeTestFile(base % "/dest/src/a.bin", QByteArray{ "OLD A" });

	OperationScript script;

	SECTION("taken by an unrenamed sibling")
	{
		script.decisions = { act(DecisionAction::Merge), renameTo(QStringLiteral("b.bin")), renameTo(QStringLiteral("c.bin")) };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 3);
		REQUIRE(script.seenPlans.size() == 2);
		const ConflictPlan& refused = script.seenPlans[1];
		REQUIRE(refused.size() == 2);
		CHECK(!refused[0].renameTargetTakenByAnotherItem);
		CHECK(refused[1].issue.source.path == ep(base % "/src/a.bin"));
		CHECK(refused[1].renameTargetTakenByAnotherItem);
		REQUIRE(refused[1].resolution.has_value());
		CHECK(refused[1].resolution->newName == QStringLiteral("b.bin"));
		CHECK(script.seenRequests.empty());
		CHECK(readFileContents(base % "/dest/src/c.bin") == patternedContents(100));
		CHECK(readFileContents(base % "/dest/src/b.bin") == patternedContents(200));
		CHECK(readFileContents(base % "/dest/src/a.bin") == QByteArray{ "OLD A" });
	}

	SECTION("taken by another rename")
	{
		writeTestFile(base % "/dest/src/b.bin", QByteArray{ "OLD B" });

		// Both collide; both renamed to the same new name - the second rename is the one refused.
		script.decisions = { act(DecisionAction::Merge), renameTo(QStringLiteral("x.bin")), renameTo(QStringLiteral("x.bin")), renameTo(QStringLiteral("y.bin")) };
		const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 3);
		REQUIRE(script.seenPlans.size() == 2);
		const ConflictPlan& refused = script.seenPlans[1];
		REQUIRE(refused.size() == 3);
		CHECK(!refused[1].renameTargetTakenByAnotherItem);
		CHECK(refused[2].renameTargetTakenByAnotherItem);
		// Listing order decides which file is planned first and keeps x.bin.
		CHECK(readFileContents(base % "/dest/src/x.bin") == readFileContents(refused[1].issue.source.path.value()));
		CHECK(readFileContents(base % "/dest/src/y.bin") == readFileContents(refused[2].issue.source.path.value()));
	}

	SECTION("taken by another root")
	{
		script.decisions = { renameTo(QStringLiteral("b.bin")), renameTo(QStringLiteral("c.bin")) };
		const auto summary = runCopy(script, { base % "/src/a.bin", base % "/src/b.bin" }, DestinationIntent::IntoDirectory, base % "/dest/src");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 2);
		REQUIRE(script.seenPlans.size() == 2);
		REQUIRE(script.seenPlans[1].size() == 1);
		CHECK(script.seenPlans[1][0].renameTargetTakenByAnotherItem);
		CHECK(readFileContents(base % "/dest/src/c.bin") == patternedContents(100));
		CHECK(readFileContents(base % "/dest/src/b.bin") == patternedContents(200));
	}
}

TEST_CASE("conflict planning: rows under a skipped root need no answer", "[planning]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src"));
	writeTestFile(base % "/src/a.bin", patternedContents(100));
	REQUIRE(QDir{}.mkpath(base % "/dest/src"));
	writeTestFile(base % "/dest/src/a.bin", QByteArray{ "OLD A" });

	OperationScript script;
	script.answerPlan = [](const ConflictPlan& plan) {
		REQUIRE(plan.size() == 2);
		return ConflictResolutions{ act(DecisionAction::Skip), std::nullopt };
	};
	const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(summary.skippedItems == 2);
	CHECK(summary.completedItems == 0);
	CHECK(script.seenRequests.empty());
	CHECK(readFileContents(base % "/dest/src/a.bin") == QByteArray{ "OLD A" });
}

TEST_CASE("conflict planning: a row left unanswered is prompted for when execution reaches it", "[planning]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/src"));
	writeTestFile(base % "/src/a.bin", patternedContents(100));
	writeTestFile(base % "/src/b.bin", patternedContents(200));
	REQUIRE(QDir{}.mkpath(base % "/dest/src"));
	writeTestFile(base % "/dest/src/a.bin", QByteArray{ "OLD A" });
	writeTestFile(base % "/dest/src/b.bin", QByteArray{ "OLD B" });

	OperationScript script;
	script.answerPlan = [](const ConflictPlan& plan) {
		REQUIRE(plan.size() == 3);
		ConflictResolutions resolutions;
		for (const PlannedConflict& row : plan)
		{
			if (row.issue.kind == IssueKind::RootDirectoryMerge)
				resolutions.emplace_back(act(DecisionAction::Merge));
			else if (row.issue.source.path.name() == QLatin1String("a.bin"))
				resolutions.emplace_back(act(DecisionAction::Skip));
			else
				resolutions.emplace_back(std::nullopt);
		}
		return resolutions;
	};
	script.decisions = { act(DecisionAction::Replace) }; // The live prompt's answer
	const auto summary = runCopy(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

	CHECK(summary.status == CompletionStatus::Completed);
	CHECK(script.seenPlans.size() == 1);
	REQUIRE(script.seenRequests.size() == 1);
	CHECK(script.seenRequests[0].issue.kind == IssueKind::FileReplacement);
	CHECK(script.seenRequests[0].issue.source.path.name() == QLatin1String("b.bin"));
	CHECK(readFileContents(base % "/dest/src/a.bin") == QByteArray{ "OLD A" });
	CHECK(readFileContents(base % "/dest/src/b.bin") == patternedContents(200));
}

TEST_CASE("conflict planning: a move plans the questions of its copy-based path", "[planning]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();

	REQUIRE(QDir{}.mkpath(base % "/dest"));

	SECTION("roots moved by rename complete during planning; a cancelled plan leaves the rest untouched")
	{
		writeTestFile(base % "/free.bin", patternedContents(100));
		writeTestFile(base % "/taken.bin", patternedContents(200));
		writeTestFile(base % "/dest/taken.bin", QByteArray{ "OLD" });

		OperationScript script;
		script.answerPlan = [&](const ConflictPlan& plan) -> std::optional<ConflictResolutions> {
			REQUIRE(plan.size() == 1);
			CHECK(plan[0].issue.source.path == ep(base % "/taken.bin"));
			CHECK(entryAbsent(base % "/free.bin")); // Already moved
			return std::nullopt; // Cancelled at the plan
		};
		const auto summary = runMove(script, { base % "/free.bin", base % "/taken.bin" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Cancelled);
		CHECK(summary.completedItems == 1);
		CHECK(readFileContents(base % "/dest/free.bin") == patternedContents(100));
		CHECK(readFileContents(base % "/taken.bin") == patternedContents(200));
		CHECK(readFileContents(base % "/dest/taken.bin") == QByteArray{ "OLD" });
	}

	SECTION("a read-only source is planned where the move is known to cross volumes")
	{
		if (readOnlySemanticsUnavailable())
			return;

		REQUIRE(QDir{}.mkpath(base % "/src"));
		writeTestFile(base % "/src/ro.bin", patternedContents(100));
		writeTestFile(base % "/src/rw.bin", patternedContents(200));
		setFileReadOnly(base % "/src/ro.bin", true);

		CFaultHookScope hooks;
		hooks.forceNativeError(Point::RenameEntry_Native, crossDeviceCode); // The root's optimistic rename

		OperationScript script{ .decisions = { act(DecisionAction::MakeWritable) } };
		const auto summary = runMove(script, { base % "/src" }, DestinationIntent::IntoDirectory, base % "/dest");

		CHECK(summary.status == CompletionStatus::Completed);
		CHECK(summary.completedItems == 3);
		CHECK(script.seenRequests.empty());
		REQUIRE(script.seenPlans.size() == 1);
		REQUIRE(script.seenPlans[0].size() == 1);
		CHECK(script.seenPlans[0][0].issue.kind == IssueKind::ReadOnlySourceRemoval);
		CHECK(script.seenPlans[0][0].issue.source.path == ep(base % "/src/ro.bin"));
		CHECK(entryAbsent(base % "/src"));
		CHECK(readFileContents(base % "/dest/src/ro.bin") == patternedContents(100));

		setFileReadOnly(base % "/dest/src/ro.bin", false);
	}
}

TEST_CASE("conflict planning: a row compares the times of the entries the copy reads and replaces", "[planning][link]")
{
	QTemporaryDir tempDir;
	REQUIRE(tempDir.isValid());
	const QString base = tempDir.path();
	if (symlinkCreationUnavailable(base))
		return;

	REQUIRE(QDir{}.mkpath(base % "/src"));
	REQUIRE(QDir{}.mkpath(base % "/dest"));
	const auto lastWrite = [](const int64_t seconds) { return thin_io::entry_times{ .last_write = thin_io::timestamp{ .seconds = seconds } }; };
	const auto writeFileWithTime = [&](const QString& path, const int64_t seconds) {
		writeTestFile(path, patternedContents(100));
		REQUIRE(setEntryTimes(path, lastWrite(seconds)));
	};
	const auto createLinkWithOwnTime = [&](const QString& target, const QString& link, const int64_t seconds) {
		REQUIRE(createFileSymlink(target, link));
		REQUIRE(setEntryTimes(link, lastWrite(seconds), thin_io::link_behavior::do_not_follow));
	};

	OperationScript script{ .decisions = { act(DecisionAction::Skip) } };
	const auto theOnlyRow = [&]() -> const PlannedConflict& {
		REQUIRE(script.seenPlans.size() == 1);
		REQUIRE(script.seenPlans[0].size() == 1);
		REQUIRE(script.seenPlans[0][0].issue.kind == IssueKind::FileReplacement);
		return script.seenPlans[0][0];
	};

	SECTION("a link pointed elsewhere since the last copy replaces the stale one, though its target is older")
	{
		writeFileWithTime(base % "/old-target.bin", 1'300'000'000);
		writeFileWithTime(base % "/new-target.bin", 1'600'000'000);
		createLinkWithOwnTime(base % "/old-target.bin", base % "/src/link.bin", 1'500'000'000);
		createLinkWithOwnTime(base % "/new-target.bin", base % "/dest/link.bin", 1'400'000'000);

		runCopy(script, { base % "/src/link.bin" }, DestinationIntent::IntoDirectory, base % "/dest");
		CHECK(compareSides(theOnlyRow()) == SideComparison::DestinationOlder);
	}

	SECTION("a broken link has a time to compare")
	{
		createLinkWithOwnTime(base % "/no-such-target", base % "/src/link.bin", 1'500'000'000);
		writeFileWithTime(base % "/dest/link.bin", 1'400'000'000);

		runCopy(script, { base % "/src/link.bin" }, DestinationIntent::IntoDirectory, base % "/dest");
		CHECK(compareSides(theOnlyRow()) == SideComparison::DestinationOlder);
	}

	SECTION("a destination link is replaced as an entry, so its own time counts")
	{
		writeFileWithTime(base % "/src/a.bin", 1'500'000'000);
		writeFileWithTime(base % "/new-target.bin", 1'600'000'000);
		createLinkWithOwnTime(base % "/new-target.bin", base % "/dest/a.bin", 1'400'000'000);

		runCopy(script, { base % "/src/a.bin" }, DestinationIntent::IntoDirectory, base % "/dest");
		CHECK(compareSides(theOnlyRow()) == SideComparison::DestinationOlder);
	}

	SECTION("a link whose target is copied compares its target's time")
	{
		writeFileWithTime(base % "/old-target.bin", 1'300'000'000);
		createLinkWithOwnTime(base % "/old-target.bin", base % "/src/link.bin", 1'500'000'000);
		writeFileWithTime(base % "/dest/link.bin", 1'400'000'000);

		runCopyOfLinkTargets(script, { base % "/src/link.bin" }, DestinationIntent::IntoDirectory, base % "/dest");
		CHECK(compareSides(theOnlyRow()) == SideComparison::DestinationNewer);
	}
}
