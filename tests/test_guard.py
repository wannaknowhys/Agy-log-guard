#!/usr/bin/env python3
"""
Automated verification suite for Agy-log-guard.
Tests both Mode A (in-place prefix-diff) and Mode B (offload + merged view)
inside temp/ without touching any real Antigravity user directory.
"""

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
    print("\n=== Test 1: Mode A (in-place prefix-diff + preempted dir recovery) ===")
    base = TEMP / "test_mode_a"
    if base.exists():
        shutil.rmtree(base)
    backing = base / "brain.backing"
    mount = base / "brain"
    backing.mkdir(parents=True)

    # Pre-create a regular directory at mount_point with a file to test auto-recovery
    (mount / "conv_preempted").mkdir(parents=True)
    (mount / "conv_preempted" / "recovered.txt").write_text("hello recovery", encoding="utf-8")

    proc = start_guard(backing, mount, offload=None)
    try:
        # 1. Verify preempted dir was merged into backing
        assert (mount / "conv_preempted" / "recovered.txt").read_text(encoding="utf-8") == "hello recovery"
        assert (backing / "conv_preempted" / "recovered.txt").exists()
        print("  [PASS] Preempted mount-point directory auto-recovered")

        # 2. Normal non-log file passthrough
        notes = mount / "conv1" / "notes.md"
        notes.parent.mkdir(parents=True, exist_ok=True)
        notes.write_text("# Plan\nInitial content\n", encoding="utf-8")
        assert notes.read_text(encoding="utf-8") == "# Plan\nInitial content\n"
        print("  [PASS] Normal file passthrough")

        # 3. Simulate Antigravity LogProgress full-file overwrite storm
        log_path = mount / "conv1" / ".system_generated" / "tasks" / "task-1.log"
        log_path.parent.mkdir(parents=True, exist_ok=True)

        buf = bytearray(b"A" * (512 * 1024))  # 512 KB initial payload
        log_path.write_bytes(buf)

        ticks = 20
        for i in range(ticks):
            line = f"tick-{i:04d}: incremental output line 1234567890abcdef\n".encode("ascii")
            buf.extend(line)
            # Mimic Go os.WriteFile: CREATE_ALWAYS truncate + full rewrite
            with open(log_path, "wb") as f:
                f.write(buf)

        actual_bytes = log_path.read_bytes()
        assert actual_bytes == bytes(buf), "Final log content mismatch after prefix-diff rewrites!"

        st = read_stats(mount)
        print(f"  [INFO] Mode A stats after {ticks} full overwrites: {st}")
        assert st["mode"] == "in_place_prefix_diff"
        assert int(st["overwrites_intercepted"]) >= ticks
        assert float(st["saved_ratio_pct"]) > 90.0, f"Expected >90% saved, got {st['saved_ratio_pct']}%"
        print(f"  [PASS] Prefix-diff saved {st['saved_ratio_pct']}% of writes ({st['saved_write_bytes']} / {st['logical_write_bytes']} bytes)")

        # 4. Non-prefix mutation fallback (completely different content of same length)
        mutated = b"Z" * len(buf)
        with open(log_path, "wb") as f:
            f.write(mutated)
        assert log_path.read_bytes() == mutated, "Fallback rewrite content mismatch!"
        st2 = read_stats(mount)
        assert int(st2["fallback_rewrites"]) >= 1
        print("  [PASS] Diverged-prefix fallback rewrite preserved exact content")

        # 5. Shorter overwrite truncation fallback
        shorter = b"Z" * 128
        with open(log_path, "wb") as f:
            f.write(shorter)
        assert log_path.read_bytes() == shorter, "Shorter overwrite truncation mismatch!"
        st3 = read_stats(mount)
        assert int(st3["truncations_committed"]) >= 1
        print("  [PASS] Shorter overwrite committed real truncation")
    finally:
        stop_guard(proc)
        time.sleep(0.5)


def test_mode_b() -> None:
    print("\n=== Test 2: Mode B (HDD offload + merged directory view) ===")
    base = TEMP / "test_mode_b"
    if base.exists():
        shutil.rmtree(base)
    backing = base / "brain.backing"
    offload = base / "offload"
    mount = base / "brain"

    # Pre-existing file on backing (simulates old SSD log before installing Mode B)
    old_tasks = backing / "conv2" / ".system_generated" / "tasks"
    old_tasks.mkdir(parents=True)
    (old_tasks / "task-0.log").write_text("legacy ssd log\n", encoding="utf-8")
    (backing / "conv2" / "plan.md").write_text("ssd artifact\n", encoding="utf-8")
    offload.mkdir(parents=True)

    proc = start_guard(backing, mount, offload=offload)
    try:
        # Write a new task-2.log with repeated full overwrites
        new_log = mount / "conv2" / ".system_generated" / "tasks" / "task-2.log"
        buf = bytearray(b"B" * (256 * 1024))
        new_log.write_bytes(buf)
        for i in range(15):
            buf.extend(f"offload-tick-{i:04d}\n".encode("ascii"))
            with open(new_log, "wb") as f:
                f.write(buf)

        # Verify physical placement
        offload_phys = offload / "conv2" / ".system_generated" / "tasks" / "task-2.log"
        backing_phys = backing / "conv2" / ".system_generated" / "tasks" / "task-2.log"
        assert offload_phys.exists(), "task-2.log should be physically stored in offload dir!"
        assert not backing_phys.exists(), "task-2.log should NOT be created in backing SSD dir!"
        assert not (offload / "conv2" / "plan.md").exists(), "Non-log artifact must stay in backing dir!"

        # Verify merged directory listing
        listed = sorted(p.name for p in (mount / "conv2" / ".system_generated" / "tasks").iterdir())
        assert listed == ["task-0.log", "task-2.log"], f"Merged listing mismatch: {listed}"
        print(f"  [PASS] Merged tasks/ directory view: {listed}")

        # Verify reading both legacy SSD log and new offloaded log through mount point
        assert (mount / "conv2" / ".system_generated" / "tasks" / "task-0.log").read_text(encoding="utf-8") == "legacy ssd log\n"
        assert new_log.read_bytes() == bytes(buf)
        print("  [PASS] Seamless reads across backing + offload roots")

        st = read_stats(mount)
        print(f"  [INFO] Mode B stats: {st}")
        assert st["mode"] == "offload_hdd_merged"
        assert float(st["saved_ratio_pct"]) > 90.0
        print(f"  [PASS] Mode B prefix-diff saved {st['saved_ratio_pct']}% of writes on offload target")
    finally:
        stop_guard(proc)
        time.sleep(0.5)


def main() -> int:
    if not EXE.exists():
        print(f"ERROR: {EXE} not found. Build first with build.bat.", file=sys.stderr)
        return 1
    test_mode_a()
    test_mode_b()
    print("\nALL TESTS PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
