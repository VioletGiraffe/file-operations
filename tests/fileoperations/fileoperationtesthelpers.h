#pragma once

// Helpers shared by all file-operation test .cpp files.

#include "fileoperations/cfilesystemmutator.h"
#include "fileoperations/coperationexecutioncontext.h"
#include "fileoperations/ctransferexecutor.h"
#include "fileoperations/cdeleteexecutor.h"

#include "foldercomparison/foldercomparison.h"

#include "link_helpers.hpp"
#include "../scriptedplananswers.h"


// Submodule includes
#include "compiler/compiler_warnings_control.h"


DISABLE_COMPILER_WARNINGS
#include "qtcore_helpers/catch_qt.hpp" // qtutils

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStringBuilder>
RESTORE_COMPILER_WARNINGS

#ifdef _WIN32
#include <Windows.h>
#else
#include <errno.h>
#include <unistd.h>
#endif

#include <stdint.h>
#include <string>

// Settable via the --std-seed command-line option; see main.cpp.
extern uint32_t g_randomSeed;

// One scripted execution environment for the executor tests: pre-scripted decisions, captured requests
// and progress, and hooks for exact-point intervention.
struct OperationScript
{
	// Answers live decision requests and, through answerPlanFromScript, the conflict plans: a test scripts its answers
	// in the order the operation asks, the planned conflicts coming before any execution-time request.
	std::vector<Decision> decisions;
	size_t nextDecision = 0;
	std::vector<DecisionRequest> seenRequests;
	std::vector<ConflictPlan> seenPlans;
	std::vector<ProgressSnapshot> progress;
	bool cancelInsteadOfAnswering = false;
	// Replaces the row-by-row scripted answers for the plans, for a test that answers by row content; nullopt cancels.
	std::function<std::optional<ConflictResolutions>(const ConflictPlan&)> answerPlan;
	// Run mid-operation, for filesystem changes at exact execution points: at every checkpoint (before
	// the cancellation predicate), and at every decision request before the scripted answer.
	std::function<void()> onCheckpoint;
	std::function<void(const DecisionRequest&)> onDecisionRequest;
	// Cancellation is requested through observable state, never by counting checkpoint calls (call order
	// is an implementation detail): the operation cancels at the first checkpoint where this holds.
	std::function<bool()> cancelAtCheckpoint;
};

inline COperationExecutionContext makeScriptedContext(OperationScript& script, const PrimaryProgressUnit primaryUnit)
{
	return COperationExecutionContext{
		primaryUnit,
		[&script] {
			if (script.onCheckpoint)
				script.onCheckpoint();
			return !script.cancelAtCheckpoint || !script.cancelAtCheckpoint();
		},
		[&script](const DecisionRequest& request) -> std::optional<Decision> {
			script.seenRequests.push_back(request);
			if (script.onDecisionRequest)
				script.onDecisionRequest(request);
			if (script.cancelInsteadOfAnswering)
				return {};
			REQUIRE(script.nextDecision < script.decisions.size());
			return script.decisions[script.nextDecision++];
		},
		[&script](const ConflictPlan& plan) -> std::optional<ConflictResolutions> {
			script.seenPlans.push_back(plan);
			if (script.cancelInsteadOfAnswering)
				return {};
			if (script.answerPlan)
				return script.answerPlan(plan);

			auto resolutions = answerPlanFromScript(plan, script.decisions, script.nextDecision);
			REQUIRE(resolutions.has_value());
			return resolutions;
		},
		[&script](const ProgressSnapshot& snapshot) { script.progress.push_back(snapshot); }
	};
}

inline Decision act(const DecisionAction action, const DecisionScope scope = DecisionScope::ThisItem)
{
	return Decision{ action, scope, {} };
}

// Answers a plan the way a front end's plan-wide button does; a row the answer does not decide stays unanswered.
inline std::function<std::optional<ConflictResolutions>(const ConflictPlan&)> planWideAnswer(const PlanWideAnswer answer)
{
	return [answer](const ConflictPlan& plan) -> std::optional<ConflictResolutions> {
		ConflictResolutions resolutions;
		for (const PlannedConflict& conflict : plan)
		{
			const auto action = planWideActionFor(conflict, answer);
			resolutions.push_back(action ? std::optional{ Decision{ *action } } : std::nullopt);
		}
		return resolutions;
	};
}

// Changing this silently un-tests a boundary: the random-tree recipe in transferexecutortests.cpp sizes files on it.
inline constexpr uint64_t defaultTransferChunkSize = 64 * 1024;

// One synchronous run of an operation, with the request validated on the way in. A case that has to interleave with
// an operation already in flight builds the executor itself: releasing a barrier takes a second thread.
inline OperationSummary runTransfer(OperationScript& script, const TransferKind kind, const QStringList& sources,
	const DestinationIntent intent, const QString& destination, const uint64_t chunkSize = defaultTransferChunkSize,
	const LinkTransferMode linkMode = LinkTransferMode::CopyLinks)
{
	const auto request = makeTransferRequest(kind, sources, intent, destination, linkMode);
	REQUIRE(request.has_value());
	auto context = makeScriptedContext(script, PrimaryProgressUnit::Bytes);
	CTransferExecutor executor{ context, chunkSize };
	return executor.run(*request);
}

inline OperationSummary runCopy(OperationScript& script, const QStringList& sources, const DestinationIntent intent,
	const QString& destination, const uint64_t chunkSize = defaultTransferChunkSize)
{
	return runTransfer(script, TransferKind::Copy, sources, intent, destination, chunkSize);
}

inline OperationSummary runCopyOfLinkTargets(OperationScript& script, const QStringList& sources, const DestinationIntent intent, const QString& destination)
{
	return runTransfer(script, TransferKind::Copy, sources, intent, destination, defaultTransferChunkSize, LinkTransferMode::CopyTargets);
}

inline OperationSummary runMove(OperationScript& script, const QStringList& sources, const DestinationIntent intent,
	const QString& destination, const uint64_t chunkSize = defaultTransferChunkSize)
{
	return runTransfer(script, TransferKind::Move, sources, intent, destination, chunkSize);
}

inline OperationSummary runDelete(OperationScript& script, const QStringList& sources)
{
	const auto request = makePermanentDeleteRequest(sources);
	REQUIRE(request.has_value());
	auto context = makeScriptedContext(script, PrimaryProgressUnit::Items);
	CDeleteExecutor executor{ context };
	return executor.run(*request);
}

inline void writeTestFile(const QString& path, const QByteArray& contents)
{
	QFile file(path);
	REQUIRE(file.open(QFile::WriteOnly));
	REQUIRE(file.write(contents) == contents.size());
}

inline QByteArray readFileContents(const QString& path)
{
	QFile file(path);
	REQUIRE(file.open(QFile::ReadOnly));
	return file.readAll();
}

inline CEntryPath ep(const QString& text)
{
	const auto path = parseOperationPath(text);
	REQUIRE(path.has_value());
	return *path;
}

// These route through the production inspectEntry, so an armed Point::InspectEntry_Native forced error is
// consumed here too. Snapshot/assert absence before opening a CFaultHookScope that arms that point, or the
// helper eats the forced error the code under test was meant to see (and its REQUIRE trips on the failure).
inline EntrySnapshot snapshotOf(const QString& text)
{
	const auto result = inspectEntry(ep(text));
	REQUIRE(result.has_value());
	REQUIRE(result->has_value());
	return **result;
}

inline bool entryAbsent(const QString& text)
{
	const auto result = inspectEntry(ep(text));
	REQUIRE(result.has_value());
	return !result->has_value();
}

inline QByteArray patternedContents(const int size)
{
	QByteArray data(size, '\0');
	char* bytes = data.data();
	for (int i = 0; i < size; ++i)
		bytes[i] = static_cast<char>(i * 31 + 7);
	return data;
}

inline size_t countTreeEntries(const QString& dir)
{
	size_t count = 0;
	const auto filters = QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System;
	for (const QString& name : QDir{ dir }.entryList(filters))
	{
		++count;
		if (QFileInfo{ dir % '/' % name }.isDir())
			count += countTreeEntries(dir % '/' % name);
	}
	return count;
}

inline const char* differenceName(const EntryDifference status)
{
	switch (status) // No default: a new EntryDifference value has to surface here as a compiler warning
	{
	case EntryDifference::OnlyInLeft: return "only in expected";
	case EntryDifference::OnlyInRight: return "only in actual";
	case EntryDifference::Different: return "differs";
	case EntryDifference::ComparisonFailed: return "unreadable";
	}

	return "?";
}

// Compares the followed shapes and file contents; exactly right for materializing transfers, where source
// links become real destination entries with the target content.
inline void requireEqualTrees(const QString& expectedDir, const QString& actualDir)
{
	// Exact pairing, spelled out: here a name differing only in letter case is a defect to catch, not a match.
	const auto comparison = compareFolders(expectedDir, actualDir, PairingMode::Exact);
	if (comparison.differences.empty())
		return;

	// Name every difference: a tree that came out wrong usually differs in more than one place, and the first
	// one alone seldom explains why.
	std::string report = "Trees differ.\n  expected: " + expectedDir.toStdString() + "\n  actual:   " + actualDir.toStdString();
	for (const FolderComparisonEntry& entry : comparison.differences)
		report += "\n  " + std::string{ differenceName(entry.status) } + ": " + entry.relativePath.toStdString();

	FAIL(report);
}

inline int stagingFileCount(const QString& directory)
{
	return static_cast<int>(QDir{ directory }.entryList({ QStringLiteral(".file-commander-copy-*") },
		QDir::Files | QDir::Hidden | QDir::System).size());
}

inline bool setEntryTimes(const QString& path, const thin_io::entry_times& times, const thin_io::link_behavior linkBehavior = thin_io::link_behavior::follow)
{
#ifdef _WIN32
	return thin_io::set_times(path.toStdWString().c_str(), times, linkBehavior);
#else
	return thin_io::set_times(QFile::encodeName(path).constData(), times, linkBehavior);
#endif
}

inline std::optional<thin_io::entry_times> getEntryTimes(const QString& path)
{
#ifdef _WIN32
	return thin_io::get_times(path.toStdWString().c_str());
#else
	return thin_io::get_times(QFile::encodeName(path).constData());
#endif
}

inline void setFileReadOnly(const QString& path, const bool readOnly)
{
	using P = QFileDevice::Permission;
	const QFileDevice::Permissions perms = readOnly
		? (P::ReadOwner | P::ReadUser | P::ReadGroup | P::ReadOther)
		: (P::ReadOwner | P::WriteOwner | P::ReadUser | P::WriteUser | P::ReadGroup | P::ReadOther);
	REQUIRE(QFile::setPermissions(path, perms));
}

// On POSIX, permission bits do not restrict root: the read-only remediation flows can never trigger.
// Nor can they where the tests' temporary directories are on a filesystem without permission bits.
inline bool readOnlySemanticsUnavailable()
{
#ifndef _WIN32
	if (::geteuid() == 0)
	{
		WARN("Running as root: file permissions do not apply, read-only sections skipped");
		return true;
	}
	if (filesystemIsFatFamily(QDir::tempPath()))
	{
		WARN("The temporary directory's filesystem has no permission bits: read-only sections skipped");
		return true;
	}
#endif
	return false;
}

inline bool linksUnsupportedByFilesystem(const QString& existingDirectory)
{
	if (!filesystemHasNoLinks(existingDirectory))
		return false;

	WARN("This filesystem has no links: link sections skipped");
	return true;
}

// FIFOs and sockets. Always false on Windows, which has neither as a filesystem entry.
inline bool specialFilesUnsupportedByFilesystem([[maybe_unused]] const QString& existingDirectory)
{
#ifndef _WIN32
	if (filesystemIsFatFamily(existingDirectory))
	{
		WARN("This filesystem has no FIFOs or sockets: section skipped");
		return true;
	}
#endif
	return false;
}

// POSIX permission bits. Always false on Windows, whose attributes exist on every filesystem.
inline bool permissionBitsUnsupportedByFilesystem([[maybe_unused]] const QString& existingDirectory)
{
#ifndef _WIN32
	if (filesystemIsFatFamily(existingDirectory))
	{
		WARN("This filesystem has no permission bits: section skipped");
		return true;
	}
#endif
	return false;
}

// Windows grants symlink creation only to an elevated process or one running under Developer Mode, so the
// coverage that needs a real reparse point cannot be unconditional. CI promises the capability by setting
// FILE_OPERATIONS_TEST_SYMLINKS: there a failure means a misconfigured runner, not a reason to drop the coverage.
// The promise covers filesystems that have links.
inline bool symlinkCreationUnavailable(const QString& writableDirectory)
{
	if (linksUnsupportedByFilesystem(writableDirectory))
		return true;

	const QString probe = writableDirectory % "/fc-symlink-probe";
	if (createFileSymlink(writableDirectory % "/fc-symlink-probe-target", probe))
	{
		REQUIRE(QFile::remove(probe));
		return false;
	}

	if (qEnvironmentVariableIsSet("FILE_OPERATIONS_TEST_SYMLINKS"))
		FAIL("FILE_OPERATIONS_TEST_SYMLINKS is set, but a symbolic link could not be created");

	WARN("Symbolic links cannot be created here: symlink sections skipped");
	return true;
}

inline thin_io::entry_times linkOwnTimes(const QString& path)
{
#ifdef _WIN32
	const auto status = thin_io::get_entry_status(path.toStdWString().c_str(), thin_io::link_behavior::do_not_follow);
#else
	const auto status = thin_io::get_entry_status(QFile::encodeName(path).constData(), thin_io::link_behavior::do_not_follow);
#endif
	REQUIRE(status.has_value());
	return status->times;
}

inline thin_io::link_definition linkDefinitionOf(const QString& path)
{
	auto definition = readLinkDefinition(ep(path));
	REQUIRE(definition.has_value());
	return std::move(*definition);
}

// A native link-creation failure that means the filesystem holds no links, for a forced Point::CreateLink_Native.
#ifdef _WIN32
inline constexpr thin_io::filesystem_error_code linksUnsupportedCode = ERROR_INVALID_FUNCTION;
#else
inline constexpr thin_io::filesystem_error_code linksUnsupportedCode = EPERM;
#endif

inline int64_t entryLastWriteSeconds(const QString& path)
{
	const auto times = getEntryTimes(path);
	REQUIRE(times.has_value());
	REQUIRE(times->last_write.is_set());
	return times->last_write.seconds;
}
