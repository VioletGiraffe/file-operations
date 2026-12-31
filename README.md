# file-operations

File operations for Qt applications: a copy / move / permanent-delete engine, its progress and decision dialogs,
directory scanning, folder comparison, and the platform shell's own file operations.

## Capabilities

**Copy, move, delete** (`fileoperations/`)

- Copy, move and permanent delete of files and whole folder trees, each run as one background job with progress
  events, pause, cancellation (also in the middle of a large file) and a final summary.
- Move renames natively where it can, whole folders included. Across volumes it copies, then removes each source
  entry only after its copy is in place.
- Copies are staged: data goes to a temporary file beside the destination, which becomes the destination by an
  atomic rename. An interrupted copy never leaves a half-written file under the real name.
- Timestamps and permissions are preserved; folders the operation creates keep their source folder's times.
- Collisions and failures arrive as decision requests the caller answers: replace, replace only a file whose contents
  differ, merge folders, rename, skip, retry, make writable, cancel. Both replacements, merge, skip and make writable
  can apply to all remaining matching cases.
- Progress in bytes for transfers and in items for delete, with speed and time remaining. Totals become exact once the
  source trees are scanned.
- Links are entries of their own: delete and move act on the link, copy recreates it storing the same target or on
  request brings over what it points to, link cycles end, and nothing reached through a directory link is ever deleted.
- Handles awkward input: unusual names, paths beyond Windows' `MAX_PATH`, FAT32 and exFAT volumes, case-only
  renames. A destination inside its own source is refused, judged by filesystem identity, not spelling.
- Requests are built from raw path text (`makeTransferRequest`, `makePermanentDeleteRequest`), validated once.
- Inline rename of a single entry; batch rename by name rules (masks, counter, find and replace) that never replaces an
  existing entry; validation of a name a user proposes for a new or renamed entry.
- The engine's delete is permanent; the engine never moves to the Trash / Recycle Bin or reads the clipboard.

**Dialogs** (`fileoperationsui/`)

- `CFileOperationDialog` runs one job and stays hidden when the operation finishes quickly. Otherwise it shows
  progress, speed and time remaining, with pause, cancel, and a background mode.
- Decisions are asked through `CFileOperationPrompt`, which offers only what the engine allows for that case.
- The completion summary stays on screen only when something needs the user's attention.

**Scanning and comparison** (`directoryscan/`, `foldercomparison/`)

- `scanDirectory()`: recursive, abortable traversal that follows directory links, detects link cycles, and can skip
  directories a caller excludes.
- `compareFolders()`: compares two folder trees, matching names exactly or across letter case and Unicode
  normalization, and reading file contents only where type and size cannot already tell files apart. Reports progress
  and can be aborted.
- `CFileContentComparer`: byte comparison of pairs of files, on Windows with their alternate data streams, or of one
  file with several others in one pass, contents only; `compareFileContents()` for a single pair.

**Shell operations** (`shelloperations/`)

- On Windows, pasting the clipboard into a folder with the shell's own Paste command. It also accepts virtual files:
  files the clipboard holds only as contents, with no path.
- `CShellOperationRunner` runs such blocking shell calls on threads of their own, and waits for them at shutdown.

## Layout

| Folder | Contents | Library |
|--------|----------|---------|
| `fileoperations/` | The engine, and the user-facing wording any front end shares. QtCore only. | `fileoperations` |
| `fileoperationsui/` | `CFileOperationDialog`, `CFileOperationPrompt`. QtWidgets. | `fileoperationsui` |
| `directoryscan/` | `scanDirectory()` and `QString`-path access to thin_io. | `fileoperations` |
| `foldercomparison/` | `compareFolders()`, `CFileContentComparer`. Needs `directoryscan`. | `fileoperations` |
| `paths/` | Path text grammar: absolute roots, lexical normalization. | `fileoperations` |
| `shelloperations/` | `CShellOperationRunner`, and the shell's own file operations. | `fileoperations` |
| `libraries/` | The library projects, and the `.pri` files a host includes to link them. | |
| `test-utils/` | Test fixtures: folder generation, random data, link creation. | `test_utils` |
| `tests/` | The suites; `tests.pro` builds them with their dependencies. | |

A host builds the projects in `libraries/` and includes `libraries/fileoperations.pri` or
`libraries/fileoperationsui.pri`, which add the library, its dependencies and their include paths.

## Dependencies

`cpputils`, `cpp-template-utils`, `qtutils` and `thin_io`, checked out beside this repository; `config.pri` holds the
paths. A host repository's `../global.pri` supplies the compiler settings when present.

## Tests

`scripts/run_tests.bat` and `scripts/run_tests.sh` build `tests/tests.pro` and run every suite; see
[doc/testing.md](doc/testing.md).

## Documentation

- [doc/architecture.md](doc/architecture.md): the engine's design, its threading and path model, the dialogs, scanning
  and comparison.
- [doc/testing.md](doc/testing.md): the suites, how to run them, and the coverage that needs special volumes.
- [doc/transfer-performance.md](doc/transfer-performance.md): measured costs of each way to compare and copy files.
- [doc/coding-style.md](doc/coding-style.md): authoring rules, including the mandatory review after concurrency changes.
