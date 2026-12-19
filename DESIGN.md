# Design — Agy-log-guard

## Problem Statement

Google Antigravity's `language_server.exe` (`(*taskImpl).LogProgress`) persists background command output to:

```
%USERPROFILE%\.gemini\antigravity\brain\<conversation_id>\.system_generated\tasks\task-<N>.log
```

Instead of appending incremental output, it calls Go's `os.WriteFile` (~1 Hz whenever output changes), which translates on Windows to `CreateFileW(..., CREATE_ALWAYS)` (truncate to 0) followed by rewriting the entire accumulated buffer from offset 0. This causes quadratic $O(N^2)$ SSD write amplification on long-running background tasks.

## Architectural Decisions

1. **Mount Scope: `brain\` only (never `conversations\`)**
   - `conversations\*.db` uses SQLite WAL mode with byte-range locking and memory-mapped I/O. Mounting only `brain\` isolates the filter to plain sequential log files and eliminates database corruption risk.

2. **Implementation Language: Pure C (Win32 Unicode + WinFsp C API)**
   - Chosen over PowerShell/C#/.NET to maintain zero runtime dependencies, minimal memory footprint, and direct synchronous control over WinFsp `Overwrite`/`Write`/`SetFileSize`/`Cleanup` callbacks.
   - `winfsp-x64.dll` is delay-loaded (`/DELAYLOAD:winfsp-x64.dll`) and resolved at runtime via `FspLoad(NULL)`.

3. **Zero-RAM-Bloat Prefix-Diff Append Engine (`src/diff_log.c`)**
   - When `Overwrite` or `SetFileSize(0)` arrives for a path matching `\.system_generated\tasks\task-<digits>.log`:
     - The backing file is **not** truncated immediately (`PendingTruncate = TRUE`).
     - Subsequent `Write(offset, buf, len)` calls compare `[offset, min(offset+len, DiskSize))` against the existing backing file in 64 KB chunks (heap-allocated per write, typically served from Windows OS Page Cache with zero physical disk read).
     - Sparse writes beyond `HighWaterWrite` during `PendingTruncate` zero-fill the gap `[HighWaterWrite, min(offset, DiskSize))` so stale pre-truncate bytes are never exposed.
     - Matching prefix chunks are skipped (0 bytes written to disk).
     - Bytes beyond `DiskSize` are appended normally.
     - If any chunk inside `[0, DiskSize)` diverges from disk content, it falls back to writing the actual bytes at that offset (`FallbackRewrites++`).
     - Concurrent open handles to the same `task-*.log` share a refcounted `AGY_LOG_STATE` (keeping `UmFileContextIsUserContext2 = 1`), so `Read`, `GetFileInfo`, and `ReadDirectory` reflect `LogicalSize` while `PendingTruncate` is active.
     - On `Flush`/`Cleanup`/`Close` by the truncating handle, if `HighWaterWrite` is smaller than `DiskSize`, the real `FileEndOfFileInfo` truncation is committed (`TruncationsCommitted++`).
   - This preserves exact file semantics while reducing write amplification from $O(N^2)$ to $O(N)$ using $O(1)$ fixed memory (~64 KB heap buffer per active write).

4. **Dual-Mode Storage Routing (`src/fs.c`)**
   - **Mode A (`offload_dir` empty)**: All files live under `backing_dir`; `task-*.log` files go through prefix-diff append in place.
   - **Mode B (`offload_dir` set)**: Non-log artifacts remain on `backing_dir` (SSD); new `task-*.log` files are created under `offload_dir` (e.g., HDD) with prefix-diff append still active. `Open`/`GetSecurityByName` check `offload_dir` first and fall back to `backing_dir` for legacy logs; `ReadDirectory` on `.system_generated\tasks` returns a deduplicated merged listing.

5. **Deployment & Failure Handling (`src/main.c`, `scripts/`)**
   - Installed under `%ProgramFiles%\Agy-log-guard` as a native Windows Service (`FspServiceRun` + `sc create ... start= auto depend= WinFsp.Launcher`) with `sc failure` auto-restart and `DispatcherStopped` support.
   - At startup, the service enables `SeBackupPrivilege` and `SeRestorePrivilege` so `LocalSystem` can faithfully preserve caller-owned ACLs and owners (`PersistentAcls = 1`); directory creation uses `NtCreateFile` with `FILE_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT` to apply `SecurityDescriptor` atomically because `CreateDirectoryW` does not pass `FILE_OPEN_FOR_BACKUP_INTENT`.
   - Directory mount points register via Windows Mount Manager (`\\.\<mount_point>`) automatically (`mountmgr=auto`, defaulting to required in SCM service mode and falling back with a warning only in non-elevated console mode), so `GetFinalPathNameByHandleW(..., VOLUME_NAME_DOS | VOLUME_NAME_GUID)`, `os.path.realpath()`, and `pathlib.Path.resolve()` succeed without `ERROR_UNRECOGNIZED_VOLUME` (1005) and without adding an extra drive letter.
   - `Create` and `Open` populate `FSP_FSCTL_OPEN_FILE_INFO.NormalizedName` using `GetFinalPathNameByHandleW(..., FILE_NAME_NORMALIZED | VOLUME_NAME_NONE)` so path resolution preserves exact NTFS filename casing instead of uppercasing.
   - All Win32 path operations dynamically allocate extended-length paths (`\\?\` / `\\?\UNC\`) up to `AGY_MAX_PATH_LEN` (32768) when approaching `MAX_PATH`.
   - `PassQueryDirectoryPattern` is disabled (`0`) so the WinFsp FSD performs NT wildcard filtering while the user-mode driver enumerates `L"*"`.
   - Configuration is stored in `%ProgramFiles%\Agy-log-guard\config.ini` (read via `GetPrivateProfileStringW`) because `LocalSystem` services resolve `%USERPROFILE%` to `systemprofile` rather than the interactive user's profile.
   - **Preempted mount-point recovery & uninstall hygiene**: Startup merges any preempted regular directory into `backing_dir` and removes stale reparse points; `uninstall.bat` waits for `STOPPED` state and removes stale reparse points (never regular directories) before restoring `backing_dir`.
   - **Live observability**: Reading `<mount_point>\.agy_log_guard_stats.txt` exposes real-time counters (intercepted overwrites, logical bytes, actual disk bytes, saved bytes, reduction ratio).
