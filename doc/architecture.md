# Architecture

The parts and how a host consumes them are in the [README](../README.md); authoring rules in
[coding-style.md](coding-style.md).

## Engine (`fileoperations/`)

The module separates synchronous policy and filesystem mechanics from its threaded UI wrapper:

```text
CFileOperationJob
  `- CTransferExecutor or CDeleteExecutor
       |- COperationExecutionContext
       |- destination resolution: resolveFileDestination(), resolveDirectoryDestination() in destinationresolver.h
       |- source manifest scan: buildSourceTree() in sourcetreebuilder.h
       |- CStagedFileCopy
       `- CFileSystemMutator
```

`fileoperationtypes.h` defines requests, issues, decisions, progress, and summaries. `centrypath.h` owns operation
paths; `newnamecheck.h` validates user-proposed names, by the platform's own rules or by Windows rules on every
platform for names that must stay portable. The UI chooses `DestinationIntent` once when building a
request; lower layers do not reinterpret it.

Important boundaries:

1. Executors are synchronous. `CFileOperationJob` is the cross-thread owner and the sole pause, cancel, decision,
   and event-queue boundary.
2. Move attempts native rename first. Only a classified cross-device result selects staged copy and owned-source
   cleanup.
3. Staged copy publishes by rename after contents and required metadata are ready. Cancellation is honored before
   publication; publication and committed source cleanup are not interruptible.
   - Windows copies the contents with `CopyFileEx`, uncached from 512 KB up. It also copies alternate data streams,
     keeps other programs from starting to write the source meanwhile, and does not tell which file failed.
     When a program that already had the source open shortens it, `CopyFileEx` succeeds with a copy of the old size, the
     rest zeros; only the last progress report tells. `transfer()` fails such a copy.
   - `CopyFileEx` must create the staging file: it refuses one that exists hidden or is held open. A flush therefore opens
     the file again, and fails while another program holds it without sharing writes.
   - POSIX copies with its own loop: uncached reads, and uncached writes from 512 KB up, where the filesystem allows them.
   - Pausing and cancelling run in `CopyFileEx`'s progress callback. That it may block and runs on the calling thread is
     undocumented; blocking it for 30 minutes worked on local NTFS.
   - The measurements: [transfer-performance.md](transfer-performance.md).
4. Links:
   - Delete and same-filesystem move act on link entries.
   - Copy and cross-device move recreate a link as itself, storing the same target, never re-resolved.
   - A copy with `LinkTransferMode::CopyTargets` materializes link targets instead, and so does a transfer where the
     user chose that for links the destination cannot hold. Materialization detects active traversal cycles and never
     removes content merely borrowed through a directory link.
   - Before the plan, a transfer creates and removes one probe link per link type in the destination folder. The
     links of a type that fails as unsupported, and those no link creation can recreate (such as a Windows volume
     mount point), are one `LinksUnsupported` question: skip them, or scan their roots again following links.
5. Manifest scanning builds the complete operation-specific tree before aggregate totals become available. Fixed
   depth and node limits bound hostile or cyclic inputs.
6. Native error classification is conservative. Narrow a platform error only when the operation's local context
   proves the meaning; unknown errors remain ordinary I/O failures.
7. Namespace decisions are path-bound. External processes can replace a source or destination between inspection,
   authorization, and mutation; eliminating that limitation would require stable identities plus handle-bound or
   conditional native operations, not another path recheck.
   - So can another operation of this app: one that overwrites the source of a cross-device move while it is copied. The move
     then deletes the new file. This is accepted. Windows does not refuse it: `thin_io::rename_entry()` replaces an open file.
8. A transfer plans before it executes. Planning inspects and scans every root, and runs the destination resolvers
   with the context recording: a conflict (collision, type mismatch, unsupported entry, read-only source of a
   copy-based move) becomes a plan row instead of a prompt, and the walk descends as if every merge were accepted.
   The plan is presented once, re-planned only while answers rename something, and its answers are stored per
   (source path, destination path, issue kind) as a queue. Execution then resolves every node again as if unplanned;
   the context answers a question from the stored queue when the same key comes up, and prompts live otherwise. Errors
   (`ActionFailed`) are never planned. Planning writes only what a move writes before its first question: the
   destination parent chain and the optimistic whole-root rename.
   - Two items planned onto one final name: a rename that causes it is refused in the plan; two unrenamed names that
     fold to one, and same-name roots from different folders, are left to execution's live prompt.
   - Whether a move crosses volumes is known only from a failed rename. Where the whole-root rename hit an existing
     destination, planning predicts it from the mount identities (`crossDevicePredicted()`); a wrong prediction costs
     unused plan rows or one live prompt, never a wrong write.
9. `ReplaceIfDifferent` is Replace with one exit before the copy: a regular file of the source's size is compared
   byte by byte (`CFileContentComparer`), and only proven equality keeps it. A file that cannot be read is replaced,
   and the replacement reports the error.
   - A destination whose contents are only in the cloud is replaced unread when its modification time is more than 2 s
     from the source's: reading it would download it, and replacing it uploads the same amount anyway.
   - A copy counts a kept file as already satisfied.
   - A move across volumes removes the source of a kept file, whose times stay the destination's own.
   - A move within a volume never gets there: it renames over the destination, which gets the source's times.

Exclusive publication degrades to a check followed by rename when the filesystem lacks an exclusive-rename
primitive. This preserves compatibility but admits a narrow external race. Publication also relies on normal
filesystem namespace persistence rather than promising power-loss transactional durability.

A case-only rename goes through a temporary sibling name where the filesystem cannot do it in one step: where the
new spelling collides with the entry itself (POSIX), or where the rename reports success and keeps the old spelling
(FAT32 and exFAT on Windows). That path is two renames with a rollback, not one atomic operation.

Known defects:

- Same-entry detection (`checkSameEntry`) compares a volume serial number plus a file ID. Two volumes cloned from one
  image share both, so an entry and its counterpart on the other volume compare as one entry. A copy or move between
  them reports such an item as already satisfied and transfers nothing.
- A move across volumes that keeps an identical destination (`ReplaceIfDifferent`) removes the source without flushing
  that destination. A power failure can lose a file that was written to the destination seconds before. Accepted.
- On Windows, a source replaced by another file between reading its metadata and copying it gives a copy with the new
  file's contents and the old one's times and attributes: `CopyFileEx` opens the source again by its path. Accepted.
- On FAT32, a copied file can keep the creation time of a file recently deleted under the same name. Windows
  filesystem tunnelling applies it when the staged copy is renamed to its final name, and on FAT32 it also matches a
  name deleted in another, since removed directory.
- On macOS, a file copied to FAT32 gets the current modification time: the driver restamps a written file after the
  source's time was applied. Only flushing every file before applying it would prevent that.

Inline rename is a separate synchronous command that reuses name, inspection, identity, and native rename
primitives. Batch rename (`batchrename`) applies inline rename per item and never replaces an existing entry.
Entry creation (`entrycreation.h`) is the same kind of command for a new folder chain or an empty file.
Test-only fault injection lives in `operationtesthooks` and compiles out of production builds.

## Paths

`paths/pathsyntax.h` is the path text grammar the libraries and their hosts share: which spellings are absolute, where
the root ends, lexical normalization.

The file-operation engine uses `CEntryPath`: an absolute `/`-separated path without a trailing separator except at
roots. Keep conversions at the type's boundaries. The parser adds operation rules to the grammar: it rejects embedded
NUL and `.`/`..` components. Win32 namespace prefixes are not absolute paths to the grammar; native-path prefixing
belongs to the native bridge. See
file-commander's `doc/planned-refactors/native-paths.md` for the remaining POSIX filename limitation.

## Job threading

`CFileOperationJob` owns one worker and a mutex/condition-variable state machine for pause, cancellation, decisions,
and the event queue. The worker emits progress, decision requests, and one summary. `processEvents()` delivers them to
the front end's `CFileOperationListener` and submits the answers it returns; it calls the listener with the mutex
released, because presenting a decision can enter a nested event loop, and never asks a question that is no longer
pending. `takeEvents()` is the raw queue, for a caller that submits its answers itself.

Progress may coalesce, while decisions and the final summary preserve ordering. State mutations used by wait
predicates occur under the same mutex before notification. Cancellation releases every wait and invalidates an
undrained decision. Job destruction cancels, wakes, and joins; owning UI objects must outlive that sequence.

## Dialogs (`fileoperationsui/`)

`CFileOperationDialog` owns one `CFileOperationJob`, is its listener, presents only the decisions offered by the
core, and formats the outcome. It may remain hidden for quick success, appear for a decision or background
operation, and keep a completed summary visible only when it needs attention. Closing an active dialog suppresses
later display but does not weaken job/listener lifetime requirements.

`CConflictListDialog` presents the conflict plan. A fresh plan with existing files or folders opens compact: counts by
kind and comparison, and Replace all / Replace older / Replace different / Skip all, which merge every folder, answer
the file replacements, and start; a plan with one top-level file or folder also offers Rename. Rows a button cannot answer (other kinds, and
for Replace older, times that do not decide) open the list with those rows selected. The list: `CConflictListModel`
shows the rows as a two-level tree (a row is the child of the last top-level row before it if that is a directory that
holds its source), action buttons apply to the selected rows that allow the action, a Select menu picks rows by kind or
comparison, and Start is enabled only once every applicable row is answered. A row under a root answered Skip or Rename
is disabled and resolves to nullopt.
A row's context menu reveals either side in the system file manager (qtutils' `revealInFileManagerInteractive`, a link as itself)
or copies its full path.

`CFileOperationPrompt` renders one decision request: only the actions the engine allows, the "remaining matching
issues" scope where permitted, and a rename row when renaming is offered.

What any front end presents the same way lives in the engine, so a host without widgets uses it too: the wording, from
request validation errors to the progress line and the completion summary, in the header-only `fileoperationtexts.h`,
with complete messages as `UserMessage` (`usermessagebox.h` shows one in a message box);
the rules (the Enter action of a prompt, whether the scope is offered, the plan-wide answers, the progress
percentages) beside the policy table in `fileoperationtypes.h`.

## Directory scanning (`directoryscan/`)

`scanDirectory()` walks a tree depth-first and reports every entry below the root, never the root itself, as the
containing folder's path plus thin_io's `directory_entry`. It can follow directory links and breaks cycles with resolved
native identity, not path text. A caller's predicate can exclude directories, which are then neither reported nor
descended into. A second predicate marks directories that a separate scan covers: they are reported but not descended
into. The engine builds its manifests with a traversal of its own.

`thinioqstring` wraps the thin_io calls the scanner makes in `QString`-path form; hosts use it too. The path and name
conversions themselves are thin_io's `qt_paths.hpp`.

## Folder comparison (`foldercomparison/`)

`compareFolders()` enumerates both trees, pairs entries by relative path (exactly, or folding case and Unicode
normalization), and reads file contents only where type and size cannot already tell a pair apart. Directory links are
followed, so a link is judged by the contents it gives access to. `CFileContentComparer` is the byte comparison
underneath. It reads uncached where the filesystem allows that; the measurements:
[transfer-performance.md](transfer-performance.md).

On Windows, equal contents are followed by the alternate data streams, as far as both volumes have them: a copy to FAT
equals its source. Directories' streams are not compared. Extended attributes on Linux and macOS are not either: the
engine does not copy them. Windows does not list the hidden stream of a file compressed with `compact /exe`, so compression
alone makes no difference.

## Shell operations (`shelloperations/`)

The shell's own file operations block until the user dismisses their progress and prompt UI, so their duration is
unbounded. `CShellOperationRunner` gives each one a thread of its own; a fixed-size pool would let one stall the rest.

- The runner's list of threads is touched only on the thread that owns the runner: `run()`, the wait, and the queued
  removal of a finished entry.
- The wait at shutdown dispatches events, never joins: the shell routes clipboard calls, and messages to its dialogs'
  owner window, through the thread that owns the runner.
- An owner window passed to an operation must outlive it; a host that cannot guarantee that passes none.
