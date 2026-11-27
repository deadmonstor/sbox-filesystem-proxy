# filesystem_stdio proxy

An experimental Windows x64 lookup cache for [sbox-public #12042](https://github.com/Facepunch/sbox-public/issues/12042). The native filesystem resolves relative paths by trying each search path in order. Additional mounts make lookups more expensive, especially when an asset is missing.

The proxy stands in for `filesystem_stdio.dll`:

- It forwards all five exports (`CreateInterface`, `InstallSchemaBindings`, `GetResourceManifests`, `GetResourceManifestCount`, `BinaryProperties_GetValue`) to Valve's DLL, renamed `filesystem_stdio_original.dll`. Every interface, vtable and object is still Valve's.
- It patches the original's imports of tier0's `FioGetBaseFileInfo` (FS_stat), `FioCreateFile` and `V_fopenUTF8` (FS_fopen), and of `FindFirstFileExW`, so lookups go through two caches:
  - **Missing directories.** Anything under a directory known not to exist fails with `ERROR_PATH_NOT_FOUND`, as the OS would.
  - **Directory listings.** Once two names have been missing from a directory that exists, the directory is listed. After that, a name or subdirectory that isn't in the listing fails with `ERROR_FILE_NOT_FOUND` or `ERROR_PATH_NOT_FOUND`. A directory the game creates starts out as an empty listing, so lookups under it never touch the disk. That's what the content build's per-job `staging\<n>` folders need: each job creates one, mounts all 17 content roots in it, and deletes it.

Neither cache ever answers "found": a file that exists is always opened or stat'd for real.

## Keeping the cache true

- Entries only come from the disk: a real `ERROR_PATH_NOT_FOUND` confirmed by probing up to the nearest existing parent, or a directory listing.
- Only plain paths are cached: drive letter, ASCII, no 8.3 names, no device names (`nul`, `com1`...), no junction, symlink or SUBST in the parent chain (checked with `GetFinalPathNameByHandle`), no case-sensitive directories.
- A name can only start existing when it, or a directory above it, is created or renamed into place:
  - **In this process:** every create, rename and hard link reaches `NtCreateFile` or `NtSetInformationFile`, which are hooked (MinHook on ntdll). A new name is added to its directory's listing, and anything at or under it is dropped, before the call returns. That covers the engine, the resource compiler, `CopyFile`, and managed `File`/`Directory` calls. Without these hooks the proxy doesn't cache anything.
  - **In other processes:** each fixed volume with entries has a recursive `ReadDirectoryChangesW` watch for file and directory names, handled the same way; an overflow drops the whole volume. The watch's echo of a name this process made in the last 2 s is skipped.
- A directory becoming a junction, symlink or mount point (`FSCTL_SET_REPARSE_POINT`, through the `NtFsControlFile` hook) or changing case sensitivity drops everything under it.
- A generation counter throws away an entry learned while an invalidation ran. A new directory only gets its empty listing if nothing appeared inside it between its create call and the update.

The one window left: a name made by another process (git, Explorer) and looked up within the watch thread's wake-up time. In the bench that was under 0.1 ms.

## Use

```bat
build.bat            :: builds into build/, then install.ps1 swaps it in
uninstall.bat        :: puts Valve's DLL back
```

`install.ps1` is safe to rerun. `Setup.bat`, and the engine's `SboxBuild build`, put Valve's DLL back whenever its hash doesn't match the artifact manifest. After either one, run `install.ps1` again and the restored DLL becomes the new original. The proxy doesn't depend on a particular build: it finds the imports by the functions' addresses, and with a missing import it just forwards.

Environment:

- `SBOX_FSPROXY=0`, or `-nofsproxy` on the command line: no hooks, forwarding only.
- `SBOX_FSPROXY=count`: hooks in, caches off. Valve's lookups are unchanged but counted and timed, which is the "before" for comparisons.
- `SBOX_FSPROXY_DIAG=1`: also log where the lookups that reach the disk go (missing names by directory, found files by directory and extension).

Each process logs to `game/logs/filesystem_proxy.log` whether the hooks went in. At a clean exit it also logs: the lookups by kind and outcome with their time, lookups per second since process start, and the caches' counters.

## Benches

### FileExists

`build/fsproxy_bench.exe [dll] [iterations]` loads a filesystem DLL, adds 23 `GAME` search paths with the file in only the 19th (the layout from the issue's trace), and drives `IBaseFileSystem::FileExists`. It checks that names made in-process are seen at once: directory create, nested create, directory rename, and file create, copy, rename and hard link into a listed directory. It also checks that a directory or file made by another process is seen within 2 s. The vtable slots it uses (`IFileSystem` 11 = `AddSearchPath`, `IBaseFileSystem` 10 = `FileExists`) come from the `ccb1a704` build.

Results on 2026-11-27, build `ccb1a704`, 5000 calls each:

| `FileExists` over 23 search paths | original | missing directories only | + listings |
|---|---|---|---|
| missing everywhere (`common/missing.hlsl`) | 529 µs | 55 µs | 15–25 µs |
| found in the 19th (`common/shared.hlsl`) | 463 µs | 68 µs | 57–85 µs |

All checks passed on both DLLs. A found file still costs one real stat (about 20–50 µs here), so the "found" row is noisy.

### sbox.exe to the menu

`measure-startup.ps1 [-Runs 3]` launches the game alternately with `SBOX_FSPROXY=count` (before) and the caches on (after), 50 s each. It closes the game through its window and reads the proxy's exit log. The game can't time this itself: this engine build never writes `data/startup-profile.json`, and its log has no line for the menu being ready. Raw logs go to `results/filesystem-proxy/<run-id>/`.

Results on 2026-11-27, build `ccb1a704`, three runs each, medians (`results/filesystem-proxy/20261127-133630-startup`):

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

`measure-editor.ps1 -Project <path.sbproj> [-Runs 2] [-Cold]` opens the editor alternately with `SBOX_FSPROXY=count` (before) and the caches on (after). "Ready" is the editor's `Bootstrap Init Done` log line, logged once the project has loaded, measured from process start. Counters come from the proxy's 2-second stats file (`SBOX_FSPROXY_SNAPSHOT=1`).

`-Cold` makes every launch compile everything. Before the first launch it moves the project's untracked `*_c` files and `.sbox/build` to `<project>-coldbench-backup`, deletes what each run compiled before the next run, and moves the originals back at the end, even if a run fails.

Results on 2026-11-27 for `the sample project` ("Deposit Not Included": 25,616 assets, 2,889 compiled files):

| sbox-dev.exe, project loaded | before | after |
|---|---|---|
| warm, 2 runs (`20261127-135711-editor-sample-project`) | 32.2 s, 32.5 s | 31.1 s, 31.3 s |
| time in lookups, warm | 45.9 s, 33.7 s | 9.3 s, 7.9 s |
| cold, 1 run (`20261127-140325-editor-sample-project`) | 126.8 s | about 114.8 s |
| time in lookups, cold | 112.6 s | 27.1 s |
| lookups, cold | 7,466,784 | 7,460,513 (7,108,664 from the caches) |
| cold, with fresh-directory listings (`20261127-142441-editor-sample-project`) | 120.3 s | 109.0 s |
| time in lookups, cold | 82.9 s | 23.4 s |
| folder-doesn't-exist lookups that reach the disk, cold | 5,203,470 | 1,105 |

The first cold "after" time (about 114.8 s) comes from the log: an earlier version of the script missed the editor appending its second launch to the same `sbox-dev.log`. Both cold runs logged the same "Unable to load prefab" errors (197 and 191). That's the cold state, scenes loading before their prefabs compile, not the proxy.

In the first cold "after" run, 105,000 folder-doesn't-exist lookups still reached the disk, all under `.sbox\build\staging\<n>\<mount>\...`. Creating `staging\<n>` for each job correctly dropped everything under it, so every job paid to relearn, at about six probe calls per entry. Fresh-directory listings take that to 190. The 8,685 opens that looked uncacheable were the content build writing its outputs (`fopen` "w"); they're counted as `write` now.

## Not covered

- Files that exist: every open and stat of one goes to disk.
- `sbox_tracy.dll` and the ETW exporter look for code in `filesystem_stdio`; Valve's code is now in `filesystem_stdio_original`.
