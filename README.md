[English](README.md) | [简体中文](README.zh-CN.md)

# Agy-log-guard

A lightweight, pure-C Windows WinFsp passthrough filesystem that eliminates Google Antigravity's quadratic SSD write amplification bug on `task-*.log` files.

## Why?

Antigravity's `language_server.exe` (`LogProgress`) persists background task output to:

```
%USERPROFILE%\.gemini\antigravity\brain\<id>\.system_generated\tasks\task-<N>.log
```

Whenever new output arrives, it calls `os.WriteFile` (~1 Hz), truncating the file and rewriting the **entire** accumulated log from byte 0. A 1 GB log adding 50 bytes/sec produces ~1 GB/sec of SSD writes.

**Agy-log-guard** mounts over `brain\` (leaving `conversations\*.db` untouched on native NTFS) and intercepts `task-*.log` overwrites:

- **Mode A (In-Place Prefix-Diff Append, no offload dir)**: Intercepts full-file truncations, compares incoming prefix chunks against the existing file (warm in OS page cache), skips identical prefix writes, and appends only the newly added tail bytes. Reduces writes from $O(N^2)$ to $O(N)$ with 100% exact file semantics.
- **Mode B (Offload HDD + Merged View)**: Applies the same prefix-diff filter while routing new `task-*.log` files to a secondary directory (e.g., an HDD), keeping other `brain\` artifacts on your SSD and presenting a transparent merged directory view to Antigravity.

## Prerequisites

- Windows 10/11 (x64)
- [WinFsp](https://winfsp.dev/) (install with **Developer** component if building from source)
- Visual Studio 2022/2026 (C++ desktop workload with CMake & Ninja), or CMake + Ninja + MSVC/Clang/MinGW in `PATH`

## Build

```bat
build.bat
```

`build.bat` automatically locates Visual Studio via `vswhere.exe`, initializes the MSVC x64 environment (`vcvars64.bat`), and builds `build\agy-log-guard.exe` with CMake + Ninja (Release).

## Test (Safe Local Simulation)

Run the automated test suite in a temporary directory (`temp\`) without touching your real `.gemini` folder:

```bat
python tests\test_guard.py
```

This verifies Mode A (prefix-diff savings >90%, diverged-prefix fallback, shorter-file truncation, preempted-directory recovery) and Mode B (offload placement, merged `tasks\` listing, seamless reads).

## Install (System-Level Auto-Start)

1. Close Antigravity completely (`Antigravity.exe` and `language_server.exe`).
2. Right-click `scripts\install.bat` and choose **Run as administrator**.
3. Confirm your Antigravity `brain` path and optionally enter an offload directory (or press **Enter** to skip for Mode A).

The installer copies `agy-log-guard.exe` and `config.ini` to `%ProgramFiles%\Agy-log-guard`, renames `brain` to `brain.backing`, and registers the auto-start Windows service `AgyLogGuard` (with crash auto-restart).

To inspect live write savings at any time:

```bat
type "%USERPROFILE%\.gemini\antigravity\brain\.agy_log_guard_stats.txt"
```

## Uninstall

Close Antigravity and run `%ProgramFiles%\Agy-log-guard\uninstall.bat` as administrator to stop the service, optionally merge offloaded logs back, and restore `brain.backing` to `brain`.

## Notes

- When running as Administrator or as the `AgyLogGuard` Windows Service (`LocalSystem`), `agy-log-guard` automatically registers directory mount points through the Windows Mount Manager (`\\.\<mount_point>`) and preserves NTFS filename casing via `NormalizedName`. This keeps `GetFinalPathNameByHandleW(..., VOLUME_NAME_DOS | VOLUME_NAME_GUID)`, Python `pathlib.Path.resolve()`, and `os.path.realpath()` working without adding an extra drive letter.
- In non-elevated console mode (`mountmgr=auto`), Mount Manager returns `STATUS_ACCESS_DENIED` and `agy-log-guard` falls back to a standard WinFsp directory mount with a warning. Pass `--mountmgr` (or `mountmgr=1` in `config.ini`) to make Mount Manager mandatory, or `--no-mountmgr` (`mountmgr=0`) to disable it.

## License

[MIT](LICENSE)
