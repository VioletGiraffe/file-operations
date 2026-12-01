#pragma once

#include "cstagedfilecopy.h"
#include "destinationresolver.h"
#include "sourcetreebuilder.h"

#include "foldercomparison/filecontentcomparison.h"


// Submodule includes
#include "filesystem_types.hpp" // thin_io: entry_identity


#include <optional>
#include <variant>
#include <vector>

class CNameClaims;
class COperationExecutionContext;

// The synchronous recursive transfer executor for copy and move. Runs entirely on the caller's thread; all
// environment interaction - checkpoints, decisions, progress, diagnostics - goes through the execution context.
// Move is rename-first: native rename is attempted at every useful owned root/subtree boundary, and only a
// classified CrossDevice result selects the staged-copy fallback with its committed source-cleanup segment.
// A run plans first: every root is inspected and scanned, its conflicts recorded through the context and presented
// as one plan; execution then resolves every node again and the context applies the planned answers.
class CTransferExecutor
{
public:
	explicit CTransferExecutor(COperationExecutionContext& context, uint64_t transferChunkSize) noexcept;

	[[nodiscard]] OperationSummary run(const TransferRequest& request);

private:
	// A selected root between planning and execution.
	struct PlannedRoot
	{
		RootTransferIntent intent;
		SourceNode tree; // A single-entry manifest for a non-directory root
		bool knownCrossDevice = false;     // Move: a rename attempt classified CrossDevice
		bool crossDevicePredicted = false; // Move, planning only: the volumes differ or cannot be compared
	};

	// --- Planning ---
	// Writes only what a move does before its first question: the destination parent chain and the optimistic
	// whole-root rename. Nothing else ends a root here: a Skip from a resolver is indistinguishable from the
	// recording's internal Skip, so execution resolves every planned root again.

	// The outcome alternative ends the root: moved by one rename, skipped, failed, cancelled.
	[[nodiscard]] std::variant<PlannedRoot, NodeOutcome> planRoot(const RootTransferIntent& intent);

	// Finds the links the destination cannot hold - a kind no link creation can recreate, or one a probe link fails
	// to be created for - and asks one LinksUnsupported question about all of them. Skip marks each of them skipped;
	// CopyLinkTargets scans every root holding one of them again, with links followed. False = cancelled.
	[[nodiscard]] bool settleUncreatableLinks(std::vector<PlannedRoot>& roots);

	// Records the conflicts, presents the plan, and re-plans while the answers change destinations (renames).
	// Leaves the context holding the final answers. False = cancelled.
	[[nodiscard]] bool resolveConflictPlan(const std::vector<PlannedRoot>& roots);
	[[nodiscard]] bool planAllRootConflicts(const std::vector<PlannedRoot>& roots);

	// Resolves the node's destination with the context recording, and descends into a directory whose destination
	// exists; below an absent destination nothing can collide, so nothing is inspected there. crossDevice selects the
	// questions a copy-based move asks of its owned sources. False = cancelled.
	[[nodiscard]] bool planSubtree(const SourceNode& node, const CEntryPath& proposedDestination, TransferNodePosition position,
		bool destinationMayExist, bool crossDevice, CNameClaims& siblingClaims);
	void publishPlanningProgress(const CEntryPath& currentEntry);

	// --- Shared by copy and move ---
	// What happens to the source entry after successful staged publication.
	enum class PublishedSourceAction
	{
		RetainSource,     // Copy, and move materialization of borrowed (reached-through-link) content
		RemoveOwnedSource // Owned move: the committed cleanup segment follows publication
	};

	// Why a rename attempt could not complete; each selects a different continuation.
	enum class RenameBlock
	{
		DestinationOccupied, // Destination resolution decides
		CrossDevice          // The staged-copy fallback takes over for this subtree
	};

	// --- Shared by copy and move ---

	// Fresh root inspection with the local ActionFailed retry policy; the outcome alternative ends the root.
	[[nodiscard]] std::variant<EntrySnapshot, NodeOutcome> inspectSourceRoot(const CEntryPath& source, LinkTransferMode linkMode);

	// The manifest with the local ActionFailed retry policy.
	[[nodiscard]] std::variant<SourceNode, NodeOutcome> buildManifestWithRetry(const EntrySnapshot& root, SourceTreeBuildMode mode);

	// Summary accounting for a root that ended before its manifest was built; the root entry itself is the only known item.
	[[nodiscard]] NodeOutcome finishUnscannedRoot(NodeOutcome outcome);

	// True, with the terminal failure recorded, when the destination lies inside the directory root itself.
	// Decided by filesystem identity: spelling cannot see aliases or the volume's case rules.
	[[nodiscard]] bool refuseDestinationInsideSource(const EntrySnapshot& root, const CEntryPath& proposedDestination);

	// Silently creates an absent destination-parent chain. nullopt means the parent is usable; an outcome
	// means its inspection/creation failure was resolved as Skip or Cancel through the ordinary ActionFailed policy.
	[[nodiscard]] std::optional<NodeOutcome> ensureDestinationParentExistsWithPolicy(
		const EntrySnapshot& source, const CEntryPath& proposedDestination);

	// Acts on an already-resolved directory disposition, re-entering resolution when the destination
	// races; owns the create-versus-merge disposition. Dispatches contents by the request kind.
	[[nodiscard]] NodeOutcome runDirectoryNode(const SourceNode& node, TransferNodePosition position, DestinationChoice choice, bool knownCrossDevice);

	// One complete staged-copy session per attempt with the local Retry/Skip/Cancel policy; for
	// RemoveOwnedSource, successful publication continues into the committed cleanup segment.
	// nullopt = a new destination collision appeared at publication; the caller re-enters resolution.
	[[nodiscard]] std::optional<NodeOutcome> stagedFileTransferWithPolicy(const EntrySnapshot& source, const CEntryPath& destination,
		ReplacementMode replacement, PublishedSourceAction sourceAction, bool makeWritableAuthorized);

	// The check before a replacement that keeps an identical destination. Shown in progress like a transfer.
	enum class DestinationContents
	{
		Identical,
		// Also when either file could not be read: the replacement reports that
		Different,
		Cancelled
	};
	[[nodiscard]] DestinationContents compareWithDestination(const EntrySnapshot& source, const CEntryPath& destination);

	// The link counterpart of stagedFileTransferWithPolicy: one copy of the link as itself per attempt.
	[[nodiscard]] std::optional<NodeOutcome> linkCopyWithPolicy(const EntrySnapshot& source, const CEntryPath& destination,
		ReplacementMode replacement, PublishedSourceAction sourceAction);

	// A node transferred as one entry - a file, a materialized file link, or a link recreated as itself - through the
	// resolution loop. An owned move renames it where the volume allows, which also gives an authorized replacement or a
	// respelled target one atomic rename; otherwise it is copied, and an owned move's source is then removed.
	[[nodiscard]] NodeOutcome transferLeafNode(const SourceNode& node, CEntryPath proposedDestination, bool knownCrossDevice);

	void abortStagedSession(CStagedFileCopy& session, const EntrySnapshot& source);
	void recordTimestampWarning(const EntrySnapshot& source, const CEntryPath& destination, const CEntryPath& failedPath, CFileSystemError error);

	void accountSkippedSubtree(const SourceNode& node);
	void accountAlreadySatisfiedSubtree(const SourceNode& node);

	// The end of the single entry progress shows as current: counted in the summary and in progress, then cleared.
	[[nodiscard]] NodeOutcome completeCurrentEntry();
	[[nodiscard]] NodeOutcome skipCurrentEntry(uint64_t plannedBytes);
	// Requires the entry's bytes already counted in progress, as compareWithDestination leaves them.
	[[nodiscard]] NodeOutcome currentEntryAlreadySatisfied();

	// --- Copy ---

	[[nodiscard]] NodeOutcome copyRoot(const PlannedRoot& root);

	// Dispatches one manifest node: a skipped link, Other handling, a single-entry transfer, or directory recursion.
	[[nodiscard]] NodeOutcome copyNode(const SourceNode& node, CEntryPath proposedDestination, TransferNodePosition position);

	// Creates/merges done: copies the children and finalizes timestamps for an operation-created directory.
	[[nodiscard]] NodeOutcome copyDirectoryContents(const SourceNode& node, const CEntryPath& destination, bool operationCreated);

	// --- Move ---

	[[nodiscard]] NodeOutcome moveRoot(const PlannedRoot& root);

	// Dispatches one manifest node: a skipped link, then rename-first for owned entries, Other handling, a single-entry
	// transfer, or directory recursion. knownCrossDevice suppresses rename attempts for the whole subtree once one
	// boundary has classified as cross-device.
	[[nodiscard]] NodeOutcome moveNode(const SourceNode& node, CEntryPath proposedDestination, TransferNodePosition position, bool knownCrossDevice);

	// Moves the children and finalizes timestamps like the copy counterpart, then removes the emptied
	// owned source directory (or link entry) through the committed cleanup policy. Cleanup requires every
	// child strictly Completed: an AlreadySatisfied child keeps its source entry in place.
	[[nodiscard]] NodeOutcome moveDirectoryContents(const SourceNode& node, const CEntryPath& destination, bool operationCreated, bool knownCrossDevice);

	// The local rename retry loop; transient failures prompt ActionFailed(RenameEntry) with Retry/Skip/Cancel.
	[[nodiscard]] std::variant<NodeOutcome, RenameBlock> renameEntryWithPolicy(const EntrySnapshot& source, const CEntryPath& destination, ReplacementMode replacement);

	// Pre-commit ReadOnlySourceRemoval for an owned non-link regular file about to take the copy-based
	// path: bool = MakeWritable authorization (held locally, applied only after publication).
	[[nodiscard]] std::variant<bool, NodeOutcome> resolveMoveReadOnlyPreflight(const EntrySnapshot& entry);

	// The committed cleanup segment: publication succeeded, so the only end states are "source removed"
	// (Completed) or one recorded terminal failure with both entries retained (Failed, or Cancelled when
	// cancellation overrides a prompt). No cancellation checkpoint; every prompt is item-only.
	[[nodiscard]] NodeOutcome removePublishedSourceWithPolicy(const EntrySnapshot& entry, const CEntryPath& destination, bool makeWritableAuthorized);

	[[nodiscard]] NodeOutcome recordTerminalCleanupFailure(const EntrySnapshot& entry, const CEntryPath& destination,
		FailureDetails failure, NodeOutcome outcome);

	// A subtree relocated by one native rename: every manifest item completed, no bytes streamed.
	void accountRenamedSubtree(const SourceNode& node);

	COperationExecutionContext& _context;
	CTransferBuffer _transferBuffer;
	std::optional<CFileContentComparer> _contentComparer; // Created by the first comparison: it holds 16 MB of buffers

	TransferKind _requestKind = TransferKind::Copy;
	LinkTransferMode _linkMode = LinkTransferMode::CopyLinks;
	std::vector<thin_io::entry_identity> _destinationAncestorIdentities;
	size_t _planningItemsFound = 0; // The current root's manifest size, for the Scanning snapshots of the planning walk
};
