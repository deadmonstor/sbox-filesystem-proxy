# s&box filesystem proxy

An experimental Windows x64 lookup cache for [sbox-public #12042](https://github.com/Facepunch/sbox-public/issues/12042). The native filesystem resolves relative paths by trying each search path in order. Additional mounts make lookups more expensive, especially when an asset is missing.

The proxy stands in for `filesystem_stdio.dll`:

- It forwards all five exports (`CreateInterface`, `InstallSchemaBindings`, `GetResourceManifests`, `GetResourceManifestCount`, `BinaryProperties_GetValue`) to Valve's DLL, renamed `filesystem_stdio_original.dll`. Every interface, vtable and object is still Valve's.
- It patches the original's imports of tier0's `FioGetBaseFileInfo` (FS_stat), `FioCreateFile` and `V_fopenUTF8` (FS_fopen), and of `FindFirstFileExW`, so lookups go through two caches:
  - **Missing directories.** Anything under a directory known not to exist fails with `ERROR_PATH_NOT_FOUND`, as the OS would.
  - **Directory listings.** Once two names have been missing from a directory that exists, the directory is listed. A name or subdirectory absent from a listing can fail without hitting the disk. A directory the game creates under a known cacheable parent can get an empty listing immediately; a watch notification for that path drops the listing.

Neither cache ever answers "found": a file that exists is always opened or stat'd for real.

## Keeping the cache true

- Entries only come from the disk: a real `ERROR_PATH_NOT_FOUND` confirmed by probing up to the nearest existing parent, or a directory listing.
- Only plain paths are cached: drive letter, ASCII, no 8.3 names, no device names (`nul`, `com1`...), no junction, symlink or SUBST in the parent chain (checked with `GetFinalPathNameByHandle`), no case-sensitive directories.
- A name can only start existing when it, or a directory above it, is created or renamed into place:
  - **In this process:** MinHook detours `NtCreateFile`, `NtSetInformationFile` and `NtFsControlFile`. For supported create, rename and hard-link operations, the destination name is added to the parent's listing and entries at or below the destination are dropped before the hook returns. Caching requires these hooks.
  - **Across processes:** a recursive `ReadDirectoryChangesW` watch covers file and directory names on each volume with entries. Every appearance drops entries at or below that path. A repeated notification may be a different object at the same path, so it is not discarded. Overflow drops the whole volume; permanent watch failure stops learning on that volume.
- In-process reparse-point and case-sensitivity changes invalidate the affected path.
- A generation counter throws away an entry learned while an invalidation ran. A new directory only gets its empty listing if nothing appeared inside it between its create call and the update.

External creates and renames can be missed until the watch delivers their notification. The watch does not cover in-place reparse-point or case-sensitivity changes by other processes. Operations through path aliases may also rely on the watch rather than synchronous invalidation. Treat the proxy as experimental, not a transparent replacement for the native filesystem.

## Use

Build on Windows x64 with Visual Studio C++ tools, CMake, Ninja, and Git. Building does not install anything.

Logging is compiled out by default. Use `build.bat -logs` or configure with `-DSBOX_PROXY_LOGS=ON` for log files, snapshots, and lookup timings. The default build still caches and exposes basic counters through `SboxFsProxy_GetStats`.

```bat
build.bat
powershell -NoProfile -File install.ps1 -GameDir "C:\path\to\game"
uninstall.bat "C:\path\to\game"
```

Close s&box before installing or uninstalling. The installer stages copies before replacing the live DLL; uninstall only replaces a proxy or restores a missing DLL. `Setup.bat` or `SboxBuild build` can restore Valve's DLL. If that happens, rerunning the installer backs up the restored version before installing the proxy again. The proxy patches only imports it finds; compatible exports and native signatures are still required.

Environment:

- `SBOX_FSPROXY=0`, or `-nofsproxy` on the command line: no hooks, forwarding only.
- `SBOX_FSPROXY=count`: lookup hooks only; no mutation hooks or caching. With logging compiled out, this is forwarding-only.
- `SBOX_FSPROXY_SNAPSHOT=1` (logs build): write per-process counters to a snapshot every two seconds while lookups continue.
- `SBOX_FSPROXY_DIAG=1` (logs build): include hot paths, directories, and extensions in the snapshots. These can contain local paths.

Logging builds write `game/logs/filesystem_proxy.log` and add lookup timings and cache counters at clean exit. The PowerShell startup and editor benchmarks require a logging build; `fsproxy_bench` works with either build.

## Backend layout

`CMakeLists.txt` selects a backend by target OS. `src/platform/windows/sources.cmake` is the only one today.

| Responsibility | Windows implementation | Linux / macOS backend |
|---|---|---|
| Load and forward the native filesystem | `proxy.cpp`, `thunks.asm`, `exports.def` | ELF forwarding on Linux; Mach-O loader and signing on macOS |
| Intercept lookups and in-process mutations | `filesystem_hooks.cpp` | Verify the shipped engine's imports and ABI before choosing an interception mechanism |
| Normalize paths, probe the disk, and receive changes | `path_key.h`, `lookup_cache.cpp` | POSIX path semantics and platform-specific change delivery; async notifications alone cannot make new names visible immediately |
| Read the clock and write diagnostics | `proxy_telemetry.cpp` | Platform clock, process identity, and log I/O |

`src/negative_cache.cpp` owns the portable miss and listing indexes, generation tracking, and subtree invalidation. The backend supplies normalized paths and guards cache access while it learns from the disk and handles change notifications. `src/proxy_stats.h` shares the stats layout with the benchmark.

`src/lookup_metrics.cpp` formats lookup reports and owns the counters. Backends supply elapsed ticks, lookup names, and a destination for the report.

Add a backend under `src/platform/linux` or `src/platform/macos` and select it in the root CMake file. Keep platform headers and dependencies there. The portable cache and telemetry tests need no engine binaries:

```sh
cmake -S . -B out/core-tests -DSBOX_PROXY_CORE_ONLY=ON
cmake --build out/core-tests --config Release
ctest --test-dir out/core-tests -C Release --output-on-failure
```

The native Windows build also includes `fsproxy_path_key_tests`, which checks lookup and mutation key rules without loading the engine. Run it with `ctest --test-dir build -R fsproxy_path_key --output-on-failure`.

## Benches

### FileExists

`build/fsproxy_bench.exe <dll> [iterations per caller] [callers]` loads the specified filesystem DLL, adds 23 `GAME` search paths with the file in only the 19th, and drives `IBaseFileSystem::FileExists`. It checks in-process creates, copies, renames, hard links and junction changes, and waits up to 2 s for each external change. Pass `0` iterations to run just the checks. Timed calls use one caller by default; parallel results are wall time divided by total calls, not per-call latency. The benchmark vtable slots (`IFileSystem` 11 = `AddSearchPath`, `IBaseFileSystem` 10 = `FileExists`) were verified against engine build `ccb1a704`; check them before using the benchmark on another build.

The timings below predate the cache and watcher cleanup. They are historical measurements, not verification of the current build.

Results on 2026-11-27, build `ccb1a704`, 5000 calls each:

| `FileExists` over 23 search paths | original | missing directories only | + listings |
|---|---|---|---|
| missing everywhere (`common/missing.hlsl`) | 529 µs | 55 µs | 15–25 µs |
| found in the 19th (`common/shared.hlsl`) | 463 µs | 68 µs | 57–85 µs |

All checks passed on both DLLs. A found file still costs one real stat (about 20–50 µs here), so the "found" row is noisy.

### sbox.exe to the menu

`measure-startup.ps1 -GameDir <path> [-Runs 3]` launches the game alternately with `SBOX_FSPROXY=count` (before) and the caches on (after), 50 s each. It closes the game through its window and reads the proxy's exit log. This measures when lookups finish, not when the menu is ready. New runs write logs to `out/benchmarks/<run-id>/`.

Results on 2026-11-27, build `ccb1a704`, three runs each, medians:

| sbox.exe start to menu | before | after |
|---|---|---|
| filesystem lookups | 280,498 | 280,498 |
| time in lookups, summed over threads | 17,906 ms | 3,847 ms |
| answered from the caches, no disk access | 0 | 247,595 (88%) |
| missing names that still reach the disk | 248,354 | about 1,100 |
| startup lookups 99% done | 27 s | 26 s |

Breakdown of the "after" run (`after-2.log`):

| lookup | answered by the caches | found on disk | missing on disk |
|---|---|---|---|
| `FioGetBaseFileInfo` | 39,540 (25 ms) | 3,930 (45 ms) | 163 (6 ms) |
| `FioCreateFile` | 114,826 (91 ms) | 14,230 (1,633 ms) | 502 (50 ms) |
| `V_fopenUTF8` | 93,221 (78 ms) | 13,684 (1,658 ms) | 402 (64 ms) |

Lookup time drops 78%. Time to the menu doesn't measurably change: the later phases start at the same moments (about 13 s and 22 s after launch) in every run. They're waiting on account information (about 5 s) and networking, not on files.

87% of what's left is opening files that exist: 31,844 opens of 24,670 different files (13,684 `.meta`, 10,182 `.vtex_c`) at about 115 µs each. Opening and closing a game file costs about 85 µs here even when repeated, against about 4.5 µs to read its attributes. With Windows Defender real-time protection on, and D: plain NTFS rather than a Dev Drive, that is the on-access scan, which no cache in this DLL can avoid.

### sbox-dev.exe opening a project

`measure-editor.ps1 -GameDir <path> -Project <path.sbproj> [-Runs 2] [-Cold]` opens the editor alternately with `SBOX_FSPROXY=count` (before) and the caches on (after). Readiness is measured from process start to `Bootstrap Init Done`; proxy counters come from its 2-second stats snapshot. New runs write logs to `out/benchmarks/<run-id>/`.

`-Cold` makes every launch compile everything. Before the first launch it moves the project's untracked `*_c` files and `.sbox/build` to `<project>-coldbench-backup`, deletes what each run compiled before the next run, and moves the originals back at the end, even if a run fails.

Results on 2026-11-27 for “Deposit Not Included” (25,616 assets, 2,889 compiled files):

| sbox-dev.exe, project loaded | before | after |
|---|---|---|
| warm, 2 runs | 32.2 s, 32.5 s | 31.1 s, 31.3 s |
| time in lookups, warm | 45.9 s, 33.7 s | 9.3 s, 7.9 s |
| cold, 1 run | 126.8 s | about 114.8 s |
| time in lookups, cold | 112.6 s | 27.1 s |
| lookups, cold | 7,466,784 | 7,460,513 (7,108,664 from the caches) |
| cold, with fresh-directory listings | 120.3 s | 109.0 s |
| time in lookups, cold | 82.9 s | 23.4 s |
| folder-doesn't-exist lookups that reach the disk, cold | 5,203,470 | 1,105 |

The first cold "after" time (about 114.8 s) comes from the log: an earlier version of the script missed the editor appending its second launch to the same `sbox-dev.log`. Both cold runs logged the same "Unable to load prefab" errors (197 and 191). That's the cold state, scenes loading before their prefabs compile, not the proxy.

In the first cold "after" run, 105,000 folder-doesn't-exist lookups still reached the disk, all under `.sbox\build\staging\<n>\<mount>\...`. Creating `staging\<n>` for each job correctly dropped everything under it, so every job paid to relearn, at about six probe calls per entry. Fresh-directory listings take that to 190. The 8,685 opens that looked uncacheable were the content build writing its outputs (`fopen` "w"); they're counted as `write` now.

## Not covered

- Files that exist: every open and stat of one goes to disk.
- `sbox_tracy.dll` and the ETW exporter look for code in `filesystem_stdio`; Valve's code is now in `filesystem_stdio_original`.

## License

The proxy source is [MIT-licensed](LICENSE). MinHook retains its own license. This repository does not distribute the original engine DLL.
