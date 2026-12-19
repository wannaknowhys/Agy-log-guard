#!/usr/bin/env python3
"""
Automated verification suite for Agy-log-guard.
Tests Mode A, Mode B, explicit SecurityDescriptor creation (Option A),
PendingTruncate consistency across handles, sparse writes, write-only handles,
long paths (> MAX_PATH), Mode B rename/delete integrity, wildcard directory
listings, and virtual stats file attributes inside temp/.
"""

import ctypes
from ctypes import wintypes
import os
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXE = ROOT / "build" / "agy-log-guard.exe"
TEMP = ROOT / "temp"

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)
shell32 = ctypes.WinDLL("shell32", use_last_error=True)
ntdll = ctypes.WinDLL("ntdll")

kernel32.CreateFileW.argtypes = [
    wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
    wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
]
kernel32.CreateFileW.restype = wintypes.HANDLE
kernel32.CreateDirectoryW.argtypes = [wintypes.LPCWSTR, wintypes.LPVOID]
kernel32.CreateDirectoryW.restype = wintypes.BOOL
kernel32.WriteFile.argtypes = [
    wintypes.HANDLE, wintypes.LPCVOID, wintypes.DWORD,
    ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID,
]
kernel32.WriteFile.restype = wintypes.BOOL
kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
kernel32.CloseHandle.restype = wintypes.BOOL
kernel32.GetFileAttributesW.argtypes = [wintypes.LPCWSTR]
kernel32.GetFileAttributesW.restype = wintypes.DWORD
kernel32.GetCurrentProcess.argtypes = []
kernel32.GetCurrentProcess.restype = wintypes.HANDLE
kernel32.LocalFree.argtypes = [wintypes.HLOCAL]
kernel32.LocalFree.restype = wintypes.HLOCAL

advapi32.OpenProcessToken.argtypes = [wintypes.HANDLE, wintypes.DWORD, ctypes.POINTER(wintypes.HANDLE)]
advapi32.OpenProcessToken.restype = wintypes.BOOL
advapi32.GetTokenInformation.argtypes = [
    wintypes.HANDLE, ctypes.c_int, wintypes.LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD),
]
advapi32.GetTokenInformation.restype = wintypes.BOOL
advapi32.ConvertSidToStringSidW.argtypes = [wintypes.LPVOID, ctypes.POINTER(wintypes.LPWSTR)]
advapi32.ConvertSidToStringSidW.restype = wintypes.BOOL
advapi32.ConvertStringSecurityDescriptorToSecurityDescriptorW.argtypes = [
    wintypes.LPCWSTR, wintypes.DWORD, ctypes.POINTER(wintypes.LPVOID), ctypes.POINTER(wintypes.DWORD),
]
advapi32.ConvertStringSecurityDescriptorToSecurityDescriptorW.restype = wintypes.BOOL
advapi32.GetNamedSecurityInfoW.argtypes = [
    wintypes.LPCWSTR, ctypes.c_int, wintypes.DWORD,
    ctypes.POINTER(wintypes.LPVOID), ctypes.POINTER(wintypes.LPVOID),
    ctypes.POINTER(wintypes.LPVOID), ctypes.POINTER(wintypes.LPVOID),
    ctypes.POINTER(wintypes.LPVOID),
]
advapi32.GetNamedSecurityInfoW.restype = wintypes.DWORD

class LUID(ctypes.Structure):
    _fields_ = [("LowPart", wintypes.DWORD), ("HighPart", wintypes.LONG)]

class LUID_AND_ATTRIBUTES(ctypes.Structure):
    _fields_ = [("Luid", LUID), ("Attributes", wintypes.DWORD)]

class TOKEN_PRIVILEGES(ctypes.Structure):
    _fields_ = [("PrivilegeCount", wintypes.DWORD), ("Privileges", LUID_AND_ATTRIBUTES * 1)]

class UNICODE_STRING(ctypes.Structure):
    _fields_ = [("Length", wintypes.USHORT), ("MaximumLength", wintypes.USHORT), ("Buffer", wintypes.LPWSTR)]

class OBJECT_ATTRIBUTES(ctypes.Structure):
    _fields_ = [
        ("Length", wintypes.ULONG),
        ("RootDirectory", wintypes.HANDLE),
        ("ObjectName", ctypes.POINTER(UNICODE_STRING)),
        ("Attributes", wintypes.ULONG),
        ("SecurityDescriptor", wintypes.LPVOID),
        ("SecurityQualityOfService", wintypes.LPVOID),
    ]

class IO_STATUS_BLOCK(ctypes.Structure):
    _fields_ = [("Status", ctypes.c_ssize_t), ("Information", ctypes.c_size_t)]

advapi32.LookupPrivilegeValueW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR, ctypes.POINTER(LUID)]
advapi32.LookupPrivilegeValueW.restype = wintypes.BOOL
advapi32.AdjustTokenPrivileges.argtypes = [
    wintypes.HANDLE, wintypes.BOOL, ctypes.POINTER(TOKEN_PRIVILEGES),
    wintypes.DWORD, wintypes.LPVOID, wintypes.LPVOID,
]
advapi32.AdjustTokenPrivileges.restype = wintypes.BOOL

ntdll.RtlDosPathNameToNtPathName_U.argtypes = [
    wintypes.LPCWSTR, ctypes.POINTER(UNICODE_STRING), ctypes.POINTER(wintypes.LPWSTR), wintypes.LPVOID,
]
ntdll.RtlDosPathNameToNtPathName_U.restype = wintypes.BOOLEAN
ntdll.RtlFreeUnicodeString.argtypes = [ctypes.POINTER(UNICODE_STRING)]
ntdll.RtlFreeUnicodeString.restype = None
ntdll.NtCreateFile.argtypes = [
    ctypes.POINTER(wintypes.HANDLE), wintypes.DWORD, ctypes.POINTER(OBJECT_ATTRIBUTES),
    ctypes.POINTER(IO_STATUS_BLOCK), ctypes.c_void_p, wintypes.ULONG, wintypes.ULONG,
    wintypes.ULONG, wintypes.ULONG, wintypes.LPVOID, wintypes.ULONG,
]
ntdll.NtCreateFile.restype = ctypes.c_long

INVALID_HANDLE_VALUE = wintypes.HANDLE(-1).value
GENERIC_WRITE = 0x40000000
FILE_SHARE_ALL = 0x01 | 0x02 | 0x04
CREATE_ALWAYS = 2
CREATE_NEW = 1
FILE_ATTRIBUTE_READONLY = 0x01
FILE_ATTRIBUTE_DIRECTORY = 0x10
FILE_ATTRIBUTE_NORMAL = 0x80
FILE_FLAG_BACKUP_SEMANTICS = 0x02000000
TOKEN_QUERY = 0x0008
TOKEN_ADJUST_PRIVILEGES = 0x0020
SE_PRIVILEGE_ENABLED = 0x00000002
TOKEN_USER_CLASS = 1
OWNER_SECURITY_INFORMATION = 0x00000001
SE_FILE_OBJECT = 1
OBJ_CASE_INSENSITIVE = 0x00000040
FILE_CREATE = 0x00000002
FILE_DIRECTORY_FILE = 0x00000001
FILE_OPEN_FOR_BACKUP_INTENT = 0x00004000
FILE_LIST_DIRECTORY = 0x0001
FILE_READ_ATTRIBUTES = 0x0080
SYNCHRONIZE = 0x00100000


class SECURITY_ATTRIBUTES(ctypes.Structure):
    _fields_ = [
        ("nLength", wintypes.DWORD),
        ("lpSecurityDescriptor", wintypes.LPVOID),
        ("bInheritHandle", wintypes.BOOL),
    ]


class SID_AND_ATTRIBUTES(ctypes.Structure):
    _fields_ = [
        ("Sid", wintypes.LPVOID),
        ("Attributes", wintypes.DWORD),
    ]


def get_current_user_sid() -> str:
    tok = wintypes.HANDLE()
    if not advapi32.OpenProcessToken(kernel32.GetCurrentProcess(), TOKEN_QUERY, ctypes.byref(tok)):
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        needed = wintypes.DWORD(0)
        advapi32.GetTokenInformation(tok, TOKEN_USER_CLASS, None, 0, ctypes.byref(needed))
        buf = ctypes.create_string_buffer(needed.value)
        if not advapi32.GetTokenInformation(tok, TOKEN_USER_CLASS, buf, needed, ctypes.byref(needed)):
            raise ctypes.WinError(ctypes.get_last_error())
        user = SID_AND_ATTRIBUTES.from_buffer(buf)
        sid_ptr = wintypes.LPWSTR()
        if not advapi32.ConvertSidToStringSidW(user.Sid, ctypes.byref(sid_ptr)):
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            return sid_ptr.value
        finally:
            kernel32.LocalFree(sid_ptr)
    finally:
        kernel32.CloseHandle(tok)


def enable_privilege(name: str) -> bool:
    tok = wintypes.HANDLE()
    if not advapi32.OpenProcessToken(
        kernel32.GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, ctypes.byref(tok)
    ):
        return False
    try:
        luid = LUID()
        if not advapi32.LookupPrivilegeValueW(None, name, ctypes.byref(luid)):
            return False
        tp = TOKEN_PRIVILEGES()
        tp.PrivilegeCount = 1
        tp.Privileges[0].Luid = luid
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED
        ctypes.set_last_error(0)
        ok = advapi32.AdjustTokenPrivileges(tok, False, ctypes.byref(tp), ctypes.sizeof(tp), None, None)
        return bool(ok) and ctypes.get_last_error() == 0
    finally:
        kernel32.CloseHandle(tok)


def nt_create_dir_with_sd(path: str, psd: wintypes.LPVOID) -> int:
    nt_name = UNICODE_STRING()
    if not ntdll.RtlDosPathNameToNtPathName_U(path, ctypes.byref(nt_name), None, None):
        raise RuntimeError(f"RtlDosPathNameToNtPathName_U failed for {path}")
    try:
        oa = OBJECT_ATTRIBUTES(
            ctypes.sizeof(OBJECT_ATTRIBUTES), None, ctypes.pointer(nt_name),
            OBJ_CASE_INSENSITIVE, psd, None,
        )
        iosb = IO_STATUS_BLOCK()
        h = wintypes.HANDLE()
        status = ntdll.NtCreateFile(
            ctypes.byref(h),
            FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
            ctypes.byref(oa),
            ctypes.byref(iosb),
            None,
            FILE_ATTRIBUTE_DIRECTORY,
            FILE_SHARE_ALL,
            FILE_CREATE,
            FILE_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT,
            None,
            0,
        )
        if status >= 0:
            kernel32.CloseHandle(h)
        return status & 0xFFFFFFFF
    finally:
        ntdll.RtlFreeUnicodeString(ctypes.byref(nt_name))


def get_owner_sid(path: str) -> str:
    owner_sid = wintypes.LPVOID()
    sd = wintypes.LPVOID()
    rc = advapi32.GetNamedSecurityInfoW(
        path, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
        ctypes.byref(owner_sid), None, None, None, ctypes.byref(sd),
    )
    if rc != 0:
        raise ctypes.WinError(rc)
    try:
        sid_str = wintypes.LPWSTR()
        if not advapi32.ConvertSidToStringSidW(owner_sid, ctypes.byref(sid_str)):
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            return sid_str.value
        finally:
            kernel32.LocalFree(sid_str)
    finally:
        kernel32.LocalFree(sd)


def ext_path(p: Path) -> str:
    s = str(p)
    if s.startswith("\\\\?\\"):
        return s
    return "\\\\?\\" + s


def clean_dir(path: Path) -> None:
    if path.exists() or os.path.lexists(ext_path(path)):
        shutil.rmtree(ext_path(path), ignore_errors=False)


def wait_for_mount(mount_point: Path, timeout: float = 10.0) -> None:
    stats = mount_point / ".agy_log_guard_stats.txt"
    deadline = time.time() + timeout
    while time.time() < deadline:
        if stats.exists():
            return
        time.sleep(0.2)
    raise RuntimeError(f"Timed out waiting for mount at {mount_point}")


def read_stats(mount_point: Path) -> dict[str, str]:
    text = (mount_point / ".agy_log_guard_stats.txt").read_text(encoding="utf-8")
    out: dict[str, str] = {}
    for line in text.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def stop_guard(proc: subprocess.Popen) -> None:
    if proc.poll() is not None:
        return
    try:
        proc.send_signal(signal.CTRL_BREAK_EVENT)
        proc.wait(timeout=5)
    except Exception:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
            proc.wait(timeout=5)


def start_guard(backing: Path, mount: Path, offload: Path | None = None) -> subprocess.Popen:
    cmd = [str(EXE), "-b", str(backing), "-m", str(mount)]
    if offload is not None:
        cmd += ["-o", str(offload)]
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        creationflags=subprocess.CREATE_NEW_PROCESS_GROUP,
    )
    try:
        wait_for_mount(mount)
    except Exception:
        stop_guard(proc)
        out, err = proc.communicate(timeout=3)
        raise RuntimeError(
            f"Mount failed.\nSTDOUT:\n{out.decode(errors='replace')}\nSTDERR:\n{err.decode(errors='replace')}"
        )
    return proc


def test_mode_a() -> None:
    print("\n=== Test 1: Mode A (in-place prefix-diff, recovery, stats attrs) ===")
    base = TEMP / "test_mode_a"
    clean_dir(base)
    backing = base / "brain.backing"
    mount = base / "brain"
    backing.mkdir(parents=True)

    (mount / "conv_preempted").mkdir(parents=True)
    (mount / "conv_preempted" / "recovered.txt").write_text("hello recovery", encoding="utf-8")

    proc = start_guard(backing, mount, offload=None)
    try:
        # 1. Preempted directory auto-recovery
        assert (mount / "conv_preempted" / "recovered.txt").read_text(encoding="utf-8") == "hello recovery"
        assert (backing / "conv_preempted" / "recovered.txt").exists()
        print("  [PASS] Preempted mount-point directory auto-recovered")

        # 2. Virtual stats file attributes (READONLY without invalid NORMAL combination)
        attrs = kernel32.GetFileAttributesW(str(mount / ".agy_log_guard_stats.txt"))
        assert attrs != 0xFFFFFFFF
        assert (attrs & FILE_ATTRIBUTE_READONLY) != 0
        assert (attrs & FILE_ATTRIBUTE_NORMAL) == 0
        is_admin = bool(shell32.IsUserAnAdmin())
        st0 = read_stats(mount)
        if is_admin:
            assert st0["mountmgr"] == "1", f"Expected mountmgr=1 when elevated, got {st0}"
            mixed = mount / "MixedCaseCheck.txt"
            mixed.write_text("case check", encoding="utf-8")
            resolved = os.path.realpath(mixed)
            assert resolved.endswith("\\MixedCaseCheck.txt"), f"Expected preserved casing, got {resolved!r}"
            assert str(mixed.resolve()).endswith("\\MixedCaseCheck.txt")
            print(f"  [PASS] Mount Manager active (mountmgr=1) & realpath/resolve preserved casing: {resolved}")
        else:
            assert st0["mountmgr"] == "0", f"Expected mountmgr=0 when non-elevated, got {st0}"
            print("  [PASS] Non-elevated console fallback active (mountmgr=0)")
        print(f"  [PASS] Stats file attributes clean (0x{attrs:X})")

        # 3. Normal non-log file passthrough
        notes = mount / "conv1" / "notes.md"
        notes.parent.mkdir(parents=True, exist_ok=True)
        notes.write_text("# Plan\nInitial content\n", encoding="utf-8")
        assert notes.read_text(encoding="utf-8") == "# Plan\nInitial content\n"
        print("  [PASS] Normal file passthrough")

        # 4. Prefix-diff overwrite storm
        log_path = mount / "conv1" / ".system_generated" / "tasks" / "task-1.log"
        log_path.parent.mkdir(parents=True, exist_ok=True)
        buf = bytearray(b"A" * (512 * 1024))
        log_path.write_bytes(buf)

        ticks = 20
        for i in range(ticks):
            buf.extend(f"tick-{i:04d}: incremental output line 1234567890abcdef\n".encode("ascii"))
            with open(log_path, "wb") as f:
                f.write(buf)

        assert log_path.read_bytes() == bytes(buf)
        st = read_stats(mount)
        assert st["mode"] == "in_place_prefix_diff"
        assert int(st["overwrites_intercepted"]) >= ticks
        assert float(st["saved_ratio_pct"]) > 90.0
        print(f"  [PASS] Prefix-diff saved {st['saved_ratio_pct']}% ({st['saved_write_bytes']} / {st['logical_write_bytes']} bytes)")

        # 5. Diverged-prefix fallback
        mutated = b"Z" * len(buf)
        with open(log_path, "wb") as f:
            f.write(mutated)
        assert log_path.read_bytes() == mutated
        st2 = read_stats(mount)
        assert int(st2["fallback_rewrites"]) >= 1
        print("  [PASS] Diverged-prefix fallback rewrite preserved exact content")

        # 6. Shorter overwrite truncation fallback
        shorter = b"Z" * 128
        with open(log_path, "wb") as f:
            f.write(shorter)
        assert log_path.read_bytes() == shorter
        st3 = read_stats(mount)
        assert int(st3["truncations_committed"]) >= 1
        print("  [PASS] Shorter overwrite committed real truncation")

        # 7. Explicit SecurityDescriptor on CreateDirectoryW/NtCreateFile & CreateFileW
        user_sid = get_current_user_sid()
        is_admin = bool(shell32.IsUserAnAdmin())
        owners_to_test: list[tuple[str, bool]] = [(user_sid, False), (user_sid, True)]
        if is_admin:
            # Plain CreateDirectoryW with Administrators group owner, plus cross-SID SYSTEM
            # owner with backup intent + SeRestorePrivilege (exercises NtCreateFile path end-to-end).
            owners_to_test.append(("S-1-5-32-544", False))
            if enable_privilege("SeRestorePrivilege") and enable_privilege("SeBackupPrivilege"):
                owners_to_test.append(("S-1-5-18", True))
        for idx, (owner_sid, use_backup_intent) in enumerate(owners_to_test):
            sddl = f"O:{owner_sid}D:(A;OICI;FA;;;{user_sid})(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"
            psd = wintypes.LPVOID()
            sd_len = wintypes.DWORD(0)
            ok = advapi32.ConvertStringSecurityDescriptorToSecurityDescriptorW(
                sddl, 1, ctypes.byref(psd), ctypes.byref(sd_len)
            )
            assert ok, f"ConvertStringSD failed: {ctypes.get_last_error()}"
            try:
                sa = SECURITY_ATTRIBUTES(ctypes.sizeof(SECURITY_ATTRIBUTES), psd, False)
                sd_dir = mount / f"sd_dir_{idx}"
                if use_backup_intent:
                    st_nt = nt_create_dir_with_sd(str(sd_dir), psd)
                    assert st_nt == 0, f"NtCreateFile dir with SD ({owner_sid}) failed: 0x{st_nt:08X}"
                else:
                    assert kernel32.CreateDirectoryW(str(sd_dir), ctypes.byref(sa)), (
                        f"CreateDirectoryW with SD ({owner_sid}) failed: {ctypes.get_last_error()}"
                    )
                sd_file = sd_dir / "owned.txt"
                file_flags = FILE_ATTRIBUTE_NORMAL | (FILE_FLAG_BACKUP_SEMANTICS if use_backup_intent else 0)
                hf = kernel32.CreateFileW(
                    str(sd_file), GENERIC_WRITE, FILE_SHARE_ALL, ctypes.byref(sa),
                    CREATE_NEW, file_flags, None,
                )
                assert hf != INVALID_HANDLE_VALUE, (
                    f"CreateFileW with SD ({owner_sid}) failed: {ctypes.get_last_error()}"
                )
                payload = b"security descriptor ok"
                written = wintypes.DWORD(0)
                assert kernel32.WriteFile(hf, payload, len(payload), ctypes.byref(written), None)
                kernel32.CloseHandle(hf)
                actual_dir_owner = get_owner_sid(str(backing / f"sd_dir_{idx}"))
                actual_file_owner = get_owner_sid(str(backing / f"sd_dir_{idx}" / "owned.txt"))
                assert actual_dir_owner == owner_sid, f"Dir owner mismatch: {actual_dir_owner} != {owner_sid}"
                assert actual_file_owner == owner_sid, f"File owner mismatch: {actual_file_owner} != {owner_sid}"
            finally:
                kernel32.LocalFree(psd)
        print(f"  [PASS] Explicit SecurityDescriptor preserved on dir/file create (owners={[o for o, _ in owners_to_test]})")

        # 8. PendingTruncate consistency (same-handle read, concurrent reader, dir listing, sparse gap, write-only)
        log9 = mount / "conv1" / ".system_generated" / "tasks" / "task-9.log"
        log9.write_bytes(b"X" * (256 * 1024))
        with open(log9, "w+b", buffering=0) as wf:
            wf.write(b"Y" * (100 * 1024))
            wf.flush()
            # Same-handle read must reflect LogicalSize (100 KB), NOT stale 256 KB
            # Note: flush commits PendingTruncate; so test BEFORE flush on a fresh overwrite
        log9.write_bytes(b"X" * (256 * 1024))
        with open(log9, "w+b", buffering=0) as wf:
            wf.write(b"Y" * (100 * 1024))
            wf.seek(0)
            same_read = wf.read()
            assert len(same_read) == 100 * 1024 and same_read == b"Y" * (100 * 1024), (
                f"Same-handle read saw wrong length/content: {len(same_read)}"
            )
            # Concurrent reader handle must also see 100 KB
            with open(log9, "rb", buffering=0) as rf:
                other_read = rf.read()
                assert len(other_read) == 100 * 1024 and other_read == b"Y" * (100 * 1024), (
                    f"Concurrent reader saw stale tail: {len(other_read)}"
                )
            # Directory listing must report LogicalSize (100 KB)
            listed_size = os.stat(log9).st_size
            assert listed_size == 100 * 1024, f"stat during PendingTruncate saw {listed_size}"
            # Sparse write beyond HighWaterWrite must zero-fill the gap
            wf.seek(128 * 1024)
            wf.write(b"END")
        final9 = log9.read_bytes()
        assert len(final9) == 128 * 1024 + 3
        assert final9[:100 * 1024] == b"Y" * (100 * 1024)
        assert final9[100 * 1024:128 * 1024] == b"\x00" * (28 * 1024), "Sparse gap leaked stale bytes!"
        assert final9[128 * 1024:] == b"END"

        # Write-only handle (GENERIC_WRITE without GENERIC_READ)
        hw = kernel32.CreateFileW(
            str(log9), GENERIC_WRITE, FILE_SHARE_ALL, None,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, None,
        )
        assert hw != INVALID_HANDLE_VALUE
        wo_data = b"write-only overwrite payload"
        wo_written = wintypes.DWORD(0)
        assert kernel32.WriteFile(hw, wo_data, len(wo_data), ctypes.byref(wo_written), None)
        kernel32.CloseHandle(hw)
        assert log9.read_bytes() == wo_data
        print("  [PASS] PendingTruncate consistency (read-back, concurrent handle, sparse zero-fill, write-only)")

        # 9. Long path (> MAX_PATH 260 chars)
        deep_dir = mount / ("d" * 60) / ("e" * 60) / ("f" * 60) / ("g" * 60) / ".system_generated" / "tasks"
        os.makedirs(ext_path(deep_dir), exist_ok=True)
        deep_log = deep_dir / "task-42.log"
        assert len(str(backing / ("d" * 60) / ("e" * 60) / ("f" * 60) / ("g" * 60) / ".system_generated" / "tasks" / "task-42.log")) > 300
        dbuf = bytearray(b"L" * (128 * 1024))
        with open(ext_path(deep_log), "wb") as f:
            f.write(dbuf)
        for i in range(5):
            dbuf.extend(f"long-{i:02d}\n".encode("ascii"))
            with open(ext_path(deep_log), "wb") as f:
                f.write(dbuf)
        with open(ext_path(deep_log), "rb") as f:
            assert f.read() == bytes(dbuf)
        print("  [PASS] Extended-length path (>300 chars) prefix-diff overwrite & readback")
    finally:
        stop_guard(proc)
        time.sleep(0.5)


def test_mode_b() -> None:
    print("\n=== Test 2: Mode B (HDD offload, merged view, wildcards, rename/delete) ===")
    base = TEMP / "test_mode_b"
    clean_dir(base)
    backing = base / "brain.backing"
    offload = base / "offload"
    mount = base / "brain"

    old_tasks = backing / "conv2" / ".system_generated" / "tasks"
    old_tasks.mkdir(parents=True)
    (old_tasks / "task-0.log").write_text("legacy ssd log\n", encoding="utf-8")
    (backing / "conv2" / "plan.md").write_text("ssd artifact\n", encoding="utf-8")
    offload.mkdir(parents=True)

    proc = start_guard(backing, mount, offload=offload)
    try:
        new_log = mount / "conv2" / ".system_generated" / "tasks" / "task-2.log"
        buf = bytearray(b"B" * (256 * 1024))
        new_log.write_bytes(buf)
        for i in range(15):
            buf.extend(f"offload-tick-{i:04d}\n".encode("ascii"))
            with open(new_log, "wb") as f:
                f.write(buf)

        offload_phys = offload / "conv2" / ".system_generated" / "tasks" / "task-2.log"
        backing_phys = backing / "conv2" / ".system_generated" / "tasks" / "task-2.log"
        assert offload_phys.exists()
        assert not backing_phys.exists()
        assert not (offload / "conv2" / "plan.md").exists()

        # Merged directory listing + wildcard filtering
        tasks_dir = mount / "conv2" / ".system_generated" / "tasks"
        listed = sorted(p.name for p in tasks_dir.iterdir())
        assert listed == ["task-0.log", "task-2.log"], f"Merged listing mismatch: {listed}"
        assert sorted(p.name for p in tasks_dir.glob("task-?.log")) == ["task-0.log", "task-2.log"]
        assert list(tasks_dir.glob("*.nope")) == []
        print(f"  [PASS] Merged tasks/ directory view & wildcards: {listed}")

        assert (tasks_dir / "task-0.log").read_text(encoding="utf-8") == "legacy ssd log\n"
        assert new_log.read_bytes() == bytes(buf)
        st = read_stats(mount)
        assert st["mode"] == "offload_hdd_merged"
        assert float(st["saved_ratio_pct"]) > 90.0
        print(f"  [PASS] Mode B prefix-diff saved {st['saved_ratio_pct']}% on offload target")

        # Cross-root promotion rename (.tmp on backing -> task-77.log on offload)
        tmp_log = tasks_dir / "task-77.log.tmp"
        promoted = tasks_dir / "task-77.log"
        tmp_log.write_bytes(b"atomic promote payload")
        assert (backing / "conv2" / ".system_generated" / "tasks" / "task-77.log.tmp").exists()
        os.replace(tmp_log, promoted)
        assert promoted.read_bytes() == b"atomic promote payload"
        assert (offload / "conv2" / ".system_generated" / "tasks" / "task-77.log").exists()
        assert not (backing / "conv2" / ".system_generated" / "tasks" / "task-77.log.tmp").exists()
        print("  [PASS] Cross-root rename (.tmp -> task-77.log) promoted cleanly to offload")

        # Non-empty offload directory blocks deleting parent dir instead of orphaning files
        off_only_dir = mount / "conv_del_check" / ".system_generated" / "tasks"
        off_only_dir.mkdir(parents=True)
        (off_only_dir / "task-1.log").write_bytes(b"keep me")
        try:
            os.rmdir(off_only_dir)
            raise AssertionError("Expected rmdir to fail when offload dir is non-empty!")
        except OSError:
            pass
        assert (offload / "conv_del_check" / ".system_generated" / "tasks" / "task-1.log").exists()
        print("  [PASS] Non-empty offload directory rejected rmdir")

        # Directory rename mirrors offload subtree
        src_conv = mount / "conv_del_check"
        dst_conv = mount / "conv_renamed"
        os.rename(src_conv, dst_conv)
        assert (dst_conv / ".system_generated" / "tasks" / "task-1.log").read_bytes() == b"keep me"
        assert (offload / "conv_renamed" / ".system_generated" / "tasks" / "task-1.log").exists()
        assert not (offload / "conv_del_check").exists()
        print("  [PASS] Directory rename mirrored offload subtree")
    finally:
        stop_guard(proc)
        time.sleep(0.5)


def test_uninstall_reparse_detection() -> None:
    print("\n=== Test 3: uninstall.bat reparse-point detection snippet ===")
    base = TEMP / "test_reparse_check"
    clean_dir(base)
    target = base / "real_target"
    junc = base / "stale_link"
    target.mkdir(parents=True)
    subprocess.run(["cmd", "/c", "mklink", "/J", str(junc), str(target)], check=True, stdout=subprocess.DEVNULL)

    ps_cmd = (
        "$i=Get-Item -LiteralPath $env:_AGY_MP -Force -ErrorAction Stop; "
        "if ($i.Attributes -band [IO.FileAttributes]::ReparsePoint) { exit 0 } else { exit 2 }"
    )
    env = os.environ.copy()
    env["_AGY_MP"] = str(junc)
    assert subprocess.run(["powershell", "-NoProfile", "-Command", ps_cmd], env=env).returncode == 0
    env["_AGY_MP"] = str(target)
    assert subprocess.run(["powershell", "-NoProfile", "-Command", ps_cmd], env=env).returncode == 2
    subprocess.run(["cmd", "/c", "rmdir", str(junc)], check=True)
    assert target.exists() and not junc.exists()
    print("  [PASS] Reparse-point detection distinguishes junctions from regular directories")


def main() -> int:
    if not EXE.exists():
        print(f"ERROR: {EXE} not found. Build first with build.bat.", file=sys.stderr)
        return 1
    test_mode_a()
    test_mode_b()
    test_uninstall_reparse_detection()
    print("\nALL TESTS PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
