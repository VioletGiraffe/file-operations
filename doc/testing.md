# Tests

The project files are authoritative for the current test set; this is the map. Every suite uses Catch2.

## Layout

`tests/tests.pro` builds the suites together with their dependencies, which are checked out beside this repository.
Each suite links the library it tests; `fileoperations_test` and `fileoperationsui_test` link the
`fileoperations_testhooks` variant, built with the fault hooks active. A host can build the same suites from its own
test tree.

| Executable | Component |
|------------|-----------|
| `fileoperations_test` | The engine: copy, move, delete, staged copy, destination and name resolution, cross-volume, hostile names; the shell operation runner |
| `foldercomparison_test` | File content and folder comparison |
| `fileoperationsui_test` | The dialog and the decision prompt |

`test-utils/` holds the shared fixtures: temporary folder generation, random data, link creation, Qt/Catch2 glue. Every
suite links `catch2_runner` (`cpp-template-utils/3rdparty/catch2/`), Catch2's implementation compiled once.

## Running them

`scripts/run_tests.bat` and `scripts/run_tests.sh` build the suites and run every executable, then report which failed.
The Windows logic lives in `run_tests.ps1`, which the batch file starts; it takes named parameters, while the shell
script takes the same options as positional keywords, in the order listed here:

| | Windows | macOS, Linux |
|---|---|---|
| Debug configuration | `-Configuration debug` | `debug` |
| Build without running, run without building | `-BuildOnly`, `-NoBuild` | `build`, `nobuild` |
| Include the slow cases | `-All` | `all` |
| One suite, plus arguments for it | `-Suite fileoperations_test "[moveexecutor]"` | `fileoperations_test "[moveexecutor]"` |

`fileoperations_test` prints "Assertion failed" lines for `cfileoperationjob.cpp` in a passing Debug run: a case submits
invalid answers to check that `CFileOperationJob` rejects them, and each rejection reports a recoverable assertion.

Every suite and its default filter live in one table at the top of each script. Each suite runs with Catch2's
`--warn NoTests`, so a filter that matches nothing fails instead of reporting success.

The scripts take the Qt kit from `QT_ROOT_DIR`, or from a git-ignored `local-env.ps1`/`local-env.sh` beside them;
the shell script also falls back to a `qmake` already on PATH.

Without `all`, the tests that work on generated data are excluded: `[executor]` and `[deleteexecutor]` in
`fileoperations_test`, which build trees of thousands of files, and `[randomdata]` in `foldercomparison_test`,
which writes about a thousand files of up to 3 MB each. Every other case in both suites still runs.

To run on FAT32 or exFAT, point `TEMP` and `TMP` at the volume: every test works in a `QTemporaryDir`. Tests that need
what those filesystems lack skip themselves there: links everywhere, alternate data streams on Windows, and on POSIX FIFOs,
sockets and permission bits.

## Kinds

| Kind | Where |
|------|-------|
| Integration tests on the real filesystem, in generated temporary trees | engine, comparison |
| Randomized runs, reproducible by `--std-seed <seed>` | `fileoperations_test`, `foldercomparison_test` |
| Fault injection through `operationtesthooks`, compiled in only with `FILE_OPERATIONS_TEST_HOOKS` | engine, dialogs |
| Headless widget tests, runnable under `QT_QPA_PLATFORM=offscreen` | `fileoperationsui_test` |

Coverage that needs a filesystem capability is skipped where it is absent, and required where its variable is set:

| Variable | Meaning |
|----------|---------|
| `FILE_OPERATIONS_TEST_SECOND_VOLUME` | A writable directory on another volume: real cross-device transfers, and comparing files across volumes |
| `FILE_OPERATIONS_TEST_CASE_SENSITIVE_VOLUME` | A writable directory on a case-sensitive filesystem |
| `FILE_OPERATIONS_TEST_SYMLINKS` | Symbolic link creation must succeed |

## Transfer benchmark

`transfer_benchmark` (`tests/transfer-benchmark`) times comparing and copying files each way they can be read and
written: memory-mapped, and on Windows also with `PrefetchVirtualMemory`; in chunks through the system cache, with and
without `sys_cache_mode::SequentialCaching`; and uncached (`sys_cache_mode::NoOsCaching`, sector-aligned). Compares also
run through `CFileContentComparer`. Copies also run through the engine's `CStagedFileCopy` and, on Windows, `CopyFileEx`
with and without `COPY_FILE_NO_BUFFERING`. It reports how much the system cache grows by each.
The results: [transfer-performance.md](transfer-performance.md).
`tests.pro` builds it, keeping a host's LTO; the test scripts never run it. `--help` lists the options.

- Five file sets, from 1,024 files of 4 KB to one of 512 MB, 740 MB per variant. `--variants` and `--sets` time a subset;
  the script passes them on. The script's volumes hold the files of up to 13 variants: `-Setup` and the passes need a
  `--variants` subset.
- `transfer_benchmark.ps1`, beside its source, owns two fixed 10 GB VHDX volumes, best put on different physical disks,
  and needs an elevated prompt; start it through `powershell -ExecutionPolicy Bypass -File`. `-Setup` creates them and
  generates the files. `-Passes N` runs the benchmark N times, `-Rounds` rounds each, and `-Log` keeps every sample.
  There is no counterpart for other platforms, so cold samples are Windows-only.
- The script finds Qt as `run_tests.ps1` does: `QT_ROOT_DIR`, or `scripts/local-env.ps1` of this repository. In a host
  checkout that keeps its own `local-env.ps1`, dot-source the host's in the same prompt first.
- Every variant has files of its own, so one remount of both volumes before a round leaves every variant's files cold
  for that round. The jobs run in a new random order every round: the drive's own cache survives a remount.
- A copy set's time runs until the destination volume is flushed, once per set: a cached write returns before its data
  reaches the disk, and a flush per file would time the drive's flush latency instead. `write` ends when the last file
  is closed. The staged copy runs as for a new file, unflushed. Flushing a volume needs the elevated prompt on Windows,
  and macOS has no call for it: there the copy times end at `write`.
- Cache growth is `SystemCache` from `GetPerformanceInfo` on Windows and `Cached` from `/proc/meminfo` on Linux,
  sampled around each set; other processes add to it.
- Confirm the cold numbers are cold: a cached compare variant must run far faster warm, the same set read again at once.
- Without `--remount`, the executable takes the two roots directly and nothing is cold: for trying it out.

## CI

CI clones the dependencies beside the checkout, builds with `-BuildOnly`/`build`, and runs with `-NoBuild`/`nobuild`.
On every platform it provides a second volume, symbolic links, and exFAT and FAT32 volumes for a further full run;
macOS and Linux also provide the case-sensitive volume. The generated-data cases run with fresh seeds, those of
`fileoperations_test` 20 times.
