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
     - Subsequent `Write(offset, buf, len)` calls compare `[offset, min(offset+len, DiskSize))` against the existing backing file in 64 KB chunks (typically served from Windows OS Page Cache with zero physical disk read).
     - Matching prefix chunks are skipped (0 bytes written to disk).
     - Bytes beyond `DiskSize` are appended normally.
     - If any chunk inside `[0, DiskSize)` diverges from disk content, it falls back to writing the actual bytes at that offset (`FallbackRewrites++`).
     - On `Cleanup`/`Close`, if the highest written offset is smaller than `DiskSize`, the real `FileEndOfFileInfo` truncation is committed (`TruncationsCommitted++`).
   - This preserves 100% exact file semantics while reducing write amplification from $O(N^2)$ to $O(N)$ using $O(1)$ fixed memory (~64 KB stack buffer).

4. **Dual-Mode Storage Routing (`src/fs.c`)**
   - **Mode A (`offload_dir` empty)**: All files live under `backing_dir`; `task-*.log` files go through prefix-diff append in place.
   - **Mode B (`offload_dir` set)**: Non-log artifacts remain on `backing_dir` (SSD); new `task-*.log` files are created under `offload_dir` (e.g., HDD) with prefix-diff append still active. `Open`/`GetSecurityByName` check `offload_dir` first and fall back to `backing_dir` for legacy logs; `ReadDirectory` on `.system_generated\tasks` returns a deduplicated merged listing.

5. **Deployment & Failure Handling (`src/main.c`, `scripts/`)**
   - Installed under `%ProgramFiles%\Agy-log-guard` as a native Windows Service (`FspServiceRun` + `sc create ... start= auto depend= WinFsp.Launcher`) with `sc failure` auto-restart.
   - Configuration is stored in `%ProgramFiles%\Agy-log-guard\config.ini` (read via `GetPrivateProfileStringW`) because `LocalSystem` services resolve `%USERPROFILE%` to `systemprofile` rather than the interactive user's profile.
   - **Preempted mount-point recovery**: If Antigravity launches before the service and creates a regular directory at `mount_point`, startup automatically merges any new files into `backing_dir` and removes the empty directory before mounting.
   - **Live observability**: Reading `<mount_point>\.agy_log_guard_stats.txt` exposes real-time counters (intercepted overwrites, logical bytes, actual disk bytes, saved bytes, reduction ratio).
