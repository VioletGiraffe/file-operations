# Transfer performance

Measured cost of comparing and copying files each way they can be read and written, from `transfer_benchmark`; how to
run it: [testing.md](testing.md), "Transfer benchmark". Figures are milliseconds for a whole set, cold, the medians of 4
samples: 2 passes of 2 rounds. The spread in brackets is (max - min) / median. MB/s is one side of the 512 MB set.

Variants, defined in the benchmark's source:
- `compare-mapped` - memory-mapped in 1 MB blocks.
- `compare-mapped-prefetch` - the same, with `PrefetchVirtualMemory` on both blocks before they are compared.
- `-read` - in chunks through the system cache; `-uncached` - `sys_cache_mode::NoOsCaching`, sector-aligned.
- `-sequential` - read with `sys_cache_mode::SequentialCaching`: `FILE_FLAG_SEQUENTIAL_SCAN`; a copy writes without it.
- `-1m` / `-8m` - the chunk size of a compare; every copy by reading uses 8 MB chunks.
- `-parallel` - a background thread reads the second file.
- `copy-uncached-read` - reads uncached and writes through the cache.
- `copy-staged` - the engine's `CStagedFileCopy`, run as for a new file. It read through a memory mapping and wrote through
  the cache in every run before "The staged copy with CopyFileEx".
- `copy-copyfileex` - `CopyFileEx`; `-nobuffering` with `COPY_FILE_NO_BUFFERING`.

## Setup

| | Separate drives | Same drive |
|---|---|---|
| CPU | Core i5-12600K: 6 P-cores, 4 E-cores; the benchmark pins itself to the P-cores | same |
| Source volume | 10 GB fixed VHDX, NTFS, on a WD PC SN720 512 GB NVMe SSD | same |
| Destination volume | 10 GB fixed VHDX, NTFS, on a Lexar ARES 2 TB NVMe SSD | 10 GB fixed VHDX, NTFS, on the source's SN720 |
| OS | Windows 11 23H2; the SN720 also holds the system's temporary folder | same |
| Toolchain | MSVC v145, Qt 6.12.1, LTO | same |
| Commit | fca0745 | same |
| File sets | 4 KB: 1,024 files; 64 KB: 512; 1 MB: 64; 16 MB: 8; 512 MB: 1 | same |

## Compare

Separate drives:

| Compare | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB | MB/s, 512 MB |
|---|---|---|---|---|---|---|
| `compare-mapped` | 236 (8%) | 269 (49%) | 136 (2%) | 259 (30%) | 938 (4%) | 546 |
| `compare-read-1m` | 241 (12%) | 133 (15%) | 91.9 (14%) | 76.8 (1%) | 278 (1%) | 1844 |
| `compare-read-8m` | 218 (17%) | 138 (6%) | 92.7 (2%) | 97.3 (7%) | 231 (3%) | 2219 |
| `compare-uncached-1m` | 219 (3%) | 134 (12%) | 76.0 (10%) | 135 (6%) | 537 (12%) | 953 |
| `compare-uncached-8m` | 205 (6%) | 160 (18%) | 76.9 (16%) | 100 (9%) | 381 (4%) | 1343 |
| `compare-uncached-8m-parallel` | 152 (7%) | 105 (11%) | 45.1 (32%) | 55.1 (7%) | 209 (13%) | 2450 |

Same drive:

| Compare | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB | MB/s, 512 MB |
|---|---|---|---|---|---|---|
| `compare-mapped` | 462 (2%) | 329 (7%) | 141 (7%) | 267 (6%) | 1061 (1%) | 482 |
| `compare-read-1m` | 456 (25%) | 219 (23%) | 105 (11%) | 100 (4%) | 345 (2%) | 1484 |
| `compare-read-8m` | 379 (9%) | 231 (16%) | 106 (5%) | 117 (5%) | 314 (1%) | 1632 |
| `compare-uncached-1m` | 394 (29%) | 219 (4%) | 81.4 (14%) | 153 (11%) | 622 (5%) | 823 |
| `compare-uncached-8m` | 456 (35%) | 219 (6%) | 82.3 (10%) | 103 (2%) | 403 (1%) | 1270 |
| `compare-uncached-8m-parallel` | 505 (28%) | 168 (6%) | 71.2 (4%) | 97.5 (2%) | 383 (1%) | 1337 |

Warm: the cached variants reading the same set again at once, separate drives / same drive:

| Compare | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB |
|---|---|---|---|---|---|
| `compare-mapped` | 28.5 / 28.9 | 32.0 / 33.7 | 35.8 / 37.0 | 71.4 / 71.4 | 280 / 287 |
| `compare-read-1m` | 16.6 / 16.9 | 11.8 / 12.1 | 10.2 / 10.2 | 33.7 / 33.7 | 134 / 138 |
| `compare-read-8m` | 16.8 / 16.9 | 12.1 / 12.9 | 10.1 / 10.2 | 36.7 / 38.0 | 162 / 165 |

## Copy

A copy's time runs until the destination volume is flushed. Separate drives:

| Copy | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB | MB/s, 512 MB |
|---|---|---|---|---|---|---|
| `copy-staged` | 270 (11%) | 232 (15%) | 130 (19%) | 191 (16%) | 718 (12%) | 713 |
| `copy-read` | 202 (6%) | 131 (17%) | 98.7 (14%) | 133 (3%) | 426 (2%) | 1201 |
| `copy-uncached-read` | 212 (7%) | 122 (5%) | 80.0 (20%) | 131 (12%) | 499 (2%) | 1027 |
| `copy-uncached` | 220 (13%) | 127 (11%) | 78.3 (20%) | 94.3 (12%) | 373 (5%) | 1373 |
| `copy-copyfileex` | 240 (19%) | 155 (43%) | 79.3 (10%) | 117 (9%) | 416 (4%) | 1230 |
| `copy-copyfileex-nobuffering` | 263 (7%) | 149 (17%) | 87.6 (29%) | 72.3 (23%) | 209 (9%) | 2446 |

Same drive:

| Copy | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB | MB/s, 512 MB |
|---|---|---|---|---|---|---|
| `copy-staged` | 264 (13%) | 222 (25%) | 145 (36%) | 222 (39%) | 1097 (39%) | 467 |
| `copy-read` | 211 (16%) | 126 (17%) | 104 (15%) | 147 (69%) | 596 (51%) | 859 |
| `copy-uncached-read` | 208 (16%) | 135 (36%) | 93.4 (15%) | 140 (5%) | 533 (3%) | 961 |
| `copy-uncached` | 235 (24%) | 157 (22%) | 99.8 (25%) | 120 (8%) | 522 (44%) | 980 |
| `copy-copyfileex` | 251 (10%) | 167 (29%) | 154 (8%) | 119 (8%) | 617 (63%) | 830 |
| `copy-copyfileex-nobuffering` | 263 (12%) | 164 (19%) | 93.8 (47%) | 136 (73%) | 460 (62%) | 1114 |

Until the last file was closed, separate drives / same drive:

| Copy | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB |
|---|---|---|---|---|---|
| `copy-staged` | 221 / 239 | 205 / 184 | 89.3 / 103 | 129 / 153 | 498 / 604 |
| `copy-read` | 177 / 188 | 98.8 / 102 | 58.9 / 68.1 | 72.1 / 80.3 | 213 / 225 |
| `copy-uncached-read` | 175 / 192 | 97.2 / 99.5 | 52.4 / 62.3 | 71.0 / 73.3 | 284 / 299 |
| `copy-uncached` | 198 / 229 | 118 / 139 | 59.5 / 87.1 | 86.4 / 109 | 352 / 512 |
| `copy-copyfileex` | 201 / 231 | 121 / 128 | 46.8 / 71.5 | 51.4 / 57.7 | 195 / 199 |
| `copy-copyfileex-nobuffering` | 239 / 247 | 133 / 145 | 69.4 / 75.5 | 59.0 / 127 | 190 / 455 |

## System cache growth

MB, separate drives. The same-drive run differs by at most 5.5 MB in any cell.

| Variant | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB |
|---|---|---|---|---|---|
| `compare-mapped` | 10 | 65 | 128 | 256 | 1024 |
| `compare-read-1m` | 10 | 65 | 128 | 256 | 1024 |
| `compare-read-8m` | 10 | 65 | 128 | 256 | 1024 |
| `compare-uncached-1m` | 2 | 1 | 0 | 0 | 0 |
| `compare-uncached-8m` | 2 | 1 | 0 | 0 | 0 |
| `compare-uncached-8m-parallel` | 2 | 1 | 0 | 0 | 0 |
| `copy-staged` | 16 | 64 | 128 | 256 | 1024 |
| `copy-read` | 11 | 64 | 128 | 256 | 1024 |
| `copy-uncached-read` | 7 | 32 | 64 | 128 | 512 |
| `copy-uncached` | 2 | 2 | 0 | 0 | 0 |
| `copy-copyfileex` | 10 | 64 | 128 | 256 | 1024 |
| `copy-copyfileex-nobuffering` | 2 | 1 | 0 | 0 | 0 |

## Findings

- The cold samples are cold: every cached compare ran at least 1.4x faster warm than cold, in every set of both runs.
  The smallest gap, `compare-read-8m` at 512 MB on separate drives, grew the cache by both files' 1024 MB while timed cold.
- Compare, separate drives: `compare-uncached-8m-parallel` is the fastest in every set. At 512 MB it is 4.5x faster
  than `compare-mapped` and 1.1x faster than `compare-read-8m`, the fastest cached variant.
- Compare, same drive: `compare-uncached-8m-parallel` is the fastest at 64 KB, 1 MB and 16 MB, by 1.3x, 1.14x and 1.03x.
  At 4 KB and 512 MB `compare-read-8m` is the fastest, at 512 MB by 1.2x.
- Compare, both runs: `compare-mapped` is the slowest from 64 KB up, 3.4-4.5x slower than the fastest variant at 512 MB.
- Moving the compared copy to the source's drive slows `compare-uncached-8m-parallel` 1.6-1.8x from 1 MB up, and
  `compare-mapped` by 3-13%.
- The 4 KB set takes 152-505 ms for every compare and 202-270 ms for every copy. Its same-drive compares spread up to 35%.
- Copy: `copy-staged` is the slowest in every set of both runs, except the same-drive 1 MB set, where `copy-copyfileex`
  is slower: 154 ms against 145. At 512 MB it is 3.4x slower than `copy-copyfileex-nobuffering` on separate drives, and
  2.4x on the same drive.
- Copy, separate drives: `copy-copyfileex-nobuffering` is the fastest at 16 MB and 512 MB, 1.3x and 1.8x faster than the
  next variant, `copy-uncached`. At 1 MB the variants other than `copy-staged` take 78-99 ms.
- Copy, same drive: `copy-copyfileex-nobuffering` has the best median at 512 MB. Most copies of 16 MB and 512 MB spread
  39-73% there, so 4 samples do not rank the variants other than `copy-staged`.
- `copy-uncached` and `copy-copyfileex-nobuffering` close their last file at 91-99% of their total time at 512 MB:
  little is left to flush. `copy-read` and `copy-copyfileex` close it at 32-50%.
- The fully uncached variants grow the system cache by at most 5 MB in any set. Every other variant grows it by about
  the bytes it reads or writes through the cache: both sides for a cached compare or copy, one side for `copy-uncached-read`.

## Read hints

Each hinted variant against its plain counterpart, timed in the same run: the separate-drives setup, one later session,
8 variants. The plain variants ran 0.85-1.24x their first run's times at 4 KB and 64 KB, and 0.97-1.05x from 1 MB up.

| Compare | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB | MB/s, 512 MB |
|---|---|---|---|---|---|---|
| `compare-mapped` | 221 (5%) | 246 (12%) | 143 (14%) | 262 (5%) | 965 (8%) | 531 |
| `compare-mapped-prefetch` | 199 (3%) | 123 (4%) | 84.2 (4%) | 152 (4%) | 613 (2%) | 836 |
| `compare-read-1m` | 205 (21%) | 152 (5%) | 96.2 (6%) | 80.4 (4%) | 278 (1%) | 1842 |
| `compare-read-1m-sequential` | 224 (7%) | 151 (11%) | 93.3 (4%) | 77.0 (4%) | 271 (14%) | 1888 |
| `compare-read-8m` | 227 (6%) | 165 (7%) | 95.9 (6%) | 98.0 (5%) | 226 (3%) | 2268 |
| `compare-read-8m-sequential` | 236 (9%) | 149 (17%) | 93.4 (6%) | 97.5 (9%) | 228 (2%) | 2250 |

| Copy | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB | MB/s, 512 MB |
|---|---|---|---|---|---|---|
| `copy-read` | 251 (25%) | 156 (11%) | 102 (5%) | 129 (10%) | 444 (2%) | 1154 |
| `copy-read-sequential` | 243 (14%) | 140 (6%) | 102 (7%) | 134 (7%) | 440 (6%) | 1163 |

| Hinted / plain | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB |
|---|---|---|---|---|---|
| `compare-mapped-prefetch` | 0.90 | 0.50 | 0.59 | 0.58 | 0.63 |
| `compare-read-1m-sequential` | 1.10 | 0.99 | 0.97 | 0.96 | 0.98 |
| `compare-read-8m-sequential` | 1.04 | 0.90 | 0.97 | 1.00 | 1.01 |
| `copy-read-sequential` | 0.97 | 0.90 | 1.00 | 1.04 | 0.99 |

Warm, as in the compare tables above:

| Warm | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB |
|---|---|---|---|---|---|
| `compare-mapped` | 28.7 | 33.8 | 36.2 | 72.7 | 284 |
| `compare-mapped-prefetch` | 31.4 | 32.7 | 42.1 | 80.8 | 326 |
| `compare-read-1m` | 17.5 | 12.4 | 10.6 | 33.3 | 138 |
| `compare-read-1m-sequential` | 16.7 | 12.6 | 10.4 | 35.4 | 143 |
| `compare-read-8m` | 16.5 | 12.7 | 10.8 | 37.8 | 173 |
| `compare-read-8m-sequential` | 17.7 | 12.5 | 10.1 | 42.9 | 166 |

- The cold samples are cold: every compare ran at least 1.3x faster warm. The smallest gap, `compare-read-8m` at 512 MB,
  grew the cache by both files' 1024 MB while timed cold.
- `compare-mapped-prefetch` takes 0.50-0.63 of `compare-mapped`'s time from 64 KB up and 0.90 at 4 KB, with spreads of
  at most 4%. It is faster than both cached chunked compares up to 1 MB, and slower from 16 MB up: 613 ms at 512 MB
  against 226 for `compare-read-8m`.
- Warm, `compare-mapped-prefetch` is up to 1.16x slower than `compare-mapped`.
- The sequential-scan variants take 0.90-1.10 of their plain counterparts' time in every set. That is within the
  plain variants' drift between the two sessions, so this run measures no effect of the hint.
- Every hinted variant grows the system cache by the same amount as its plain counterpart, within 1 MB.

## Copies to a hard disk

Destination: a 2 GB fixed VHDX, NTFS, on a 6 TB SATA hard disk (ST6000VX001). The source volume and the rest of the setup
are those of the separate-drives run. Five copy variants, up to 16 MB, 2 passes of 2 rounds. Cells: median (min-max), ms.

Until the destination volume is flushed:

| Copy | 4 KB | 64 KB | 1 MB | 16 MB |
|---|---|---|---|---|
| `copy-read` | 1019 (985-1080) | 1058 (1017-1124) | 1070 (866-1128) | 1411 (1263-1843) |
| `copy-uncached-read` | 1053 (1024-1129) | 989 (777-1079) | 1054 (764-1075) | 1443 (1235-1590) |
| `copy-uncached` | 765 (503-1086) | 741 (550-977) | 710 (693-793) | 1174 (1129-1303) |
| `copy-copyfileex` | 1030 (947-1092) | 997 (963-1060) | 1006 (749-1041) | 1508 (1210-1721) |
| `copy-copyfileex-nobuffering` | 855 (704-1035) | 922 (759-1113) | 774 (716-893) | 1235 (1162-1257) |

Until the last file was closed:

| Copy | 4 KB | 64 KB | 1 MB | 16 MB |
|---|---|---|---|---|
| `copy-read` | 395 (229-578) | 263 (199-282) | 104 (100-120) | 128 (82-182) |
| `copy-uncached-read` | 356 (191-516) | 144 (108-226) | 70.6 (51-112) | 115 (73-326) |
| `copy-uncached` | 545 (269-948) | 346 (266-466) | 533 (486-586) | 995 (993-1152) |
| `copy-copyfileex` | 307 (220-442) | 183 (137-242) | 54.8 (51-73) | 101 (50-117) |
| `copy-copyfileex-nobuffering` | 592 (417-840) | 615 (371-874) | 503 (470-536) | 1026 (982-1073) |

- Flushed, the uncached variants (`copy-uncached`, `copy-copyfileex-nobuffering`) have the lower median in every set:
  1.1-1.5x faster than their cached counterparts, `copy-read` and `copy-copyfileex`. Only `copy-uncached` at 64 KB and
  1 MB is clear of its counterpart's range.
- The flushed medians of a cached variant and its uncached counterpart differ by 0.07-0.36 s in every set, from 4 MB to
  128 MB of data: the difference does not grow in proportion to the data.
- Until the last file was closed, the cached variants have the lower median in every set: 1.4-1.9x at 4 KB and 8-10x at
  16 MB. The ranges overlap at 4 KB, and for `copy-read` and `copy-uncached` at 64 KB.
- `copy-uncached-read`, which writes through the cache, is on the side of the cached variants in both measures.
- At 4 KB and 64 KB the uncached variants depend on the round: round 2 of a pass took 0.5-0.75 of round 1 on average, and
  round 1 was within 13% of the cached variants. Their medians average two levels of two samples each. The cause was not
  measured.
- The flushed times of the cached variants are 1.0-1.1 s at 4 KB, 64 KB and 1 MB, for 4, 32 and 64 MB of data.
- `CStagedFileCopy` writes files below 512 KB through the cache. The cutoff was chosen between the measured 64 KB and 1 MB
  sets: nothing between them was measured.

## Compare: buffers kept or allocated per pair

`compare-engine` is `CFileContentComparer`, which keeps its two 8 MB buffers; "per pair" is a variant that made a new
comparer for each pair, removed from the benchmark afterwards. Both sides on the SN720, uncached, no remount, 4 rounds in
each of 2 passes. Cells: median ms, pass 1 / pass 2.

| Compare | 4 KB | 64 KB | 1 MB | 16 MB |
|---|---|---|---|---|
| `compare-engine` | 189 / 190 | 166 / 165 | 60.9 / 59.8 | 95.5 / 95.6 |
| Per pair | 211 / 205 | 188 / 180 | 78.7 / 78.5 | 110 / 109 |
| `compare-uncached-8m` | 188 / 177 | 161 / 157 | 62.1 / 58.7 | 96.7 / 94.9 |

- A new pair of buffers per pair costs 8-31% of the time: most at 1 MB.
- `compare-engine` is within 2% of `compare-uncached-8m` from 1 MB up, and up to 7% slower at 4 KB and 64 KB.

## The staged copy with CopyFileEx

`copy-staged` before and after `CStagedFileCopy` moved from a mapped read with cached writes to `CopyFileEx`, cached below
512 KB. The separate-drives setup, one later session, 2 passes of 2 rounds. The other three variants did not change:
they show the drift between the sessions.

Until the destination volume is flushed, earlier / now (spread now):

| Copy | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB |
|---|---|---|---|---|---|
| `copy-staged` | 270 / 358 (21%) | 232 / 214 (14%) | 130 / 89.9 (22%) | 191 / 66.7 (33%) | 718 / 202 (9%) |
| `copy-read` | 202 / 244 (22%) | 131 / 143 (27%) | 98.7 / 101 (14%) | 133 / 137 (18%) | 426 / 440 (21%) |
| `copy-copyfileex` | 240 / 277 (9%) | 155 / 159 (12%) | 79.3 / 99.8 (12%) | 117 / 118 (3%) | 416 / 375 (1%) |
| `copy-copyfileex-nobuffering` | 263 / 270 (7%) | 149 / 149 (12%) | 87.6 / 80.8 (12%) | 72.3 / 66.8 (38%) | 209 / 200 (4%) |

Until the last file was closed, earlier / now (spread now):

| Copy | 4 KB | 64 KB | 1 MB | 16 MB | 512 MB |
|---|---|---|---|---|---|
| `copy-staged` | 221 / 316 (14%) | 205 / 193 (19%) | 89.3 / 83.1 (14%) | 129 / 59.2 (40%) | 498 / 195 (8%) |
| `copy-read` | 177 / 205 (19%) | 98.8 / 110 (23%) | 58.9 / 67.2 (8%) | 72.1 / 77.6 (32%) | 213 / 223 (39%) |
| `copy-copyfileex` | 201 / 241 (8%) | 121 / 135 (21%) | 46.8 / 71.4 (13%) | 51.4 / 57.8 (6%) | 195 / 162 (2%) |
| `copy-copyfileex-nobuffering` | 239 / 259 (7%) | 133 / 140 (11%) | 69.4 / 71.1 (11%) | 59.0 / 57.4 (44%) | 190 / 192 (6%) |

- `copy-staged`, flushed, takes 0.28 of its earlier time at 512 MB, 0.35 at 16 MB and 0.69 at 1 MB. The unchanged variants
  drifted 0.90-1.26 there.
- At 64 KB it takes 0.92 of its earlier time, and the unchanged variants 0.99-1.09.
- At 4 KB it takes 1.33 of its earlier time, and the unchanged variants 1.03-1.21. In the same session it takes 1.3 times as
  long as `copy-copyfileex`, which has no staging name, metadata or rename.
- `copy-staged` does not grow the system cache from 1 MB up.

## Hiding the staging file

Three forms of `copy-staged` in one run, through a switch that was removed afterwards. Both sides on the SN720, warm sources,
no remount, no flush: 8 rounds in each of 2 passes, shuffled. Cells: median ms until the last file was closed, pass 1 / pass 2.

| | 4 KB | 64 KB |
|---|---|---|
| Hidden, then times and permissions by path | 264 / 263 | 140 / 140 |
| Hidden, then times and permissions through one handle | 242 / 246 | 128 / 132 |
| Not hidden, then times by path | 221 / 226 | 116 / 119 |
| `copy-copyfileex` | 101 / 102 | 58 / 61 |

- Not hiding the staging file takes 14-17% off the copy, 38-44 us per file. One handle for both takes 5-9% off, 16-18 us.
- `CStagedFileCopy` therefore hides staging files from 512 KB up only: the copy of a smaller file is visible while it lasts.
