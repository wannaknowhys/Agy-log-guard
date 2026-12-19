[English](README.md) | [简体中文](README.zh-CN.md)

# Agy-log-guard

一个轻量级纯 C 实现的 Windows WinFsp 透传文件系统，用于根治 Google Antigravity 后台任务日志 `task-*.log` 引发的 SSD 疯狂全量覆写问题。

## 背景与原理

Antigravity 的 `language_server.exe`（`LogProgress`）在保存后台任务输出时，会以约每秒 1 次的频率调用 `os.WriteFile` 截断并**从头全量重写**：

```
%USERPROFILE%\.gemini\antigravity\brain\<id>\.system_generated\tasks\task-<N>.log
```

当日志增长到数百 MB 或 GB 级时，即使每秒仅新增几十字节，也会产生二次方级别（$O(N^2)$）的 SSD 写放大。

**Agy-log-guard** 仅挂载 `brain\` 目录（不触碰 `conversations\*.db`，彻底规避 SQLite WAL 锁风险），支持两种模式：

- **模式 A（无 Offload 目录：原地前缀差值追加）**：拦截 `task-*.log` 的全量截断覆写，将新写入的前缀与底层已有内容（常驻 Windows 页缓存，几乎零物理盘读）逐块比对，一致部分直接跳过落盘，仅追加真正新增的尾部字节；若内容发生非前缀修改或变短，自动回退真实写入/截断，保证 100% 文件语义一致。
- **模式 B（有 Offload HDD 目录：过滤后转落盘 + 透明合并视图）**：在同样启用前缀差值过滤的基础上，将新建的 `task-*.log` 落盘到指定的机械硬盘/独立目录，其余 `brain\` 产物留在原 SSD，并对 Antigravity 提供透明合并的目录列表与读取视图。

## 环境要求

- Windows 10/11 (x64)
- 已安装 [WinFsp](https://winfsp.dev/)（从源码编译时请勾选 **Developer** 组件）
- 已安装 Visual Studio 2022/2026（含 MSVC + CMake + Ninja），或已在 `PATH` 配置 CMake + Ninja + C 编译器

## 构建

```bat
build.bat
```

`build.bat` 会自动通过 `vswhere.exe` 定位 Visual Studio 并初始化 MSVC x64 环境（`vcvars64.bat`），然后使用 CMake + Ninja 构建 `build\agy-log-guard.exe`。

## 本地模拟测试（不触碰真实目录）

在临时目录 `temp\` 下完整验证模式 A 与模式 B：

```bat
python tests\test_guard.py
```

测试覆盖：前缀差值拦截率（>90% 写入节省）、非前缀修改回退、短文件截断回退、抢占目录自动合并恢复、Offload 物理分流与合并目录枚举。

## 安装（系统级开机自启）

1. 完全退出 Antigravity（确保 `Antigravity.exe` 与 `language_server.exe` 不在运行）。
2. 右键以**管理员身份运行** `scripts\install.bat`。
3. 确认检测到的 `brain` 路径，随后可输入 Offload 目录路径（模式 B）或直接回车跳过（模式 A）。

安装器会将程序与 `config.ini` 拷贝到 `%ProgramFiles%\Agy-log-guard`，将原 `brain` 重命名为 `brain.backing`，并注册开机自启、崩溃自动拉起的系统服务 `AgyLogGuard`。

随时查看实时拦截统计：

```bat
type "%USERPROFILE%\.gemini\antigravity\brain\.agy_log_guard_stats.txt"
```

## 卸载

关闭 Antigravity 后，以管理员身份运行 `%ProgramFiles%\Agy-log-guard\uninstall.bat`，即可停止并移除服务、按需合并回 Offload 日志，并将 `brain.backing` 无损还原为 `brain`。

## 说明

- 以管理员身份或系统服务 `AgyLogGuard`（`LocalSystem`）运行时，`agy-log-guard` 会自动通过 Windows Mount Manager（`\\.\<mount_point>`）注册目录挂载点，并通过 `NormalizedName` 保留 NTFS 原始文件名大小写；`GetFinalPathNameByHandleW(..., VOLUME_NAME_DOS | VOLUME_NAME_GUID)`、Python `pathlib.Path.resolve()` 和 `os.path.realpath()` 均可正常工作，且无需额外盘符。
- 在非提权控制台模式下（`mountmgr=auto`），Mount Manager 会返回 `STATUS_ACCESS_DENIED`，程序将打印警告并回退到普通 WinFsp 目录挂载。可通过 `--mountmgr`（或 `config.ini` 中 `mountmgr=1`）强制要求 Mount Manager，或用 `--no-mountmgr`（`mountmgr=0`）显式关闭。

## 开源协议

[MIT](LICENSE)
