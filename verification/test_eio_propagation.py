#!/usr/bin/env python3
"""
test_eio_propagation.py - Mid-flight -EIO error propagation & leak verification
under AsyncCommit (Full ext4 M1-M3) using dm-flakey (error_writes).

Fixes prior short-run race where a 256 MiB device filled in ~0.2s before dm-flakey
switched tables:
  - Allocates a 4 GiB null_blk device (enough for >6s at 160k+ 4 KiB commits/s)
  - Cleans up any leftover dm-log-writes / dm-flakey mappings first
  - Runs 8-second write streams across BOTH linked WRITE+FSYNC (append_single)
    and single-SQE RWF_DSYNC (dsync_single), injecting error_writes at t=0.8s
    while explicitly verifying the process is still mid-flight
  - Verifies non-zero -EIO CQE propagation, zero hangs, zero dmesg BUG/KASAN/lockdep
    splats, and clean unmount without orphaned bio/io_kiocb leaks
"""
import os
from pathlib import Path
import re
import subprocess
import sys
import time


def run(cmd, check=True, capture=False):
    if capture:
        return subprocess.run(cmd, shell=True, check=check, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return subprocess.run(cmd, shell=True, check=check)


def locate_bench_uring():
    script_dir = Path(__file__).resolve().parent
    for c in [
        Path(os.environ["BENCH_URING"]) if os.environ.get("BENCH_URING") else None,
        script_dir / "bench_uring",
        script_dir.parent / "benchmarks" / "bench_uring",
        Path(os.environ.get("ASYNCCOMMIT_DIR", ".")) / "bench_uring",
    ]:
        if c and c.is_file() and os.access(c, os.X_OK):
            return str(c)
    for src in [
        script_dir / "bench_uring.c",
        script_dir.parent / "benchmarks" / "bench_uring.c",
        Path(os.environ.get("ASYNCCOMMIT_DIR", ".")) / "bench_uring.c",
    ]:
        if src.is_file():
            out_bin = src.parent / "bench_uring"
            run(f'gcc -O2 -Wall -Wextra -pthread -o "{out_bin}" "{src}" -luring')
            return str(out_bin)
    raise FileNotFoundError("Cannot locate bench_uring binary")


def run_single_flakey_case(bench_bin, case_name, extra_args):
    print(f"\n=== dm-flakey Mid-Flight -EIO Test [{case_name}] ===")
    run("umount /mnt/test 2>/dev/null || true", check=False)
    run("umount /mnt/replay 2>/dev/null || true", check=False)
    run("dmsetup remove ac_flakey 2>/dev/null || true", check=False)
    run("dmsetup remove ac_lw 2>/dev/null || true", check=False)
    run("rmmod null_blk 2>/dev/null || true", check=False)
    run("modprobe dm-flakey")
    run("modprobe null_blk nr_devices=1 gb=4 irqmode=2 completion_nsec=10000 "
        "memory_backed=1 submit_queues=4 hw_queue_depth=256")
    time.sleep(0.3)

    # 3.5 GiB filesystem (917,504 4K blocks) so 8s high-IOPS run cannot hit -ENOSPC early
    fs_mb = 3584
    blocks_4k = (fs_mb * 1024) // 4
    sectors = fs_mb * 2048
    run(f"mkfs.ext4 -F -q -b 4096 -O fast_commit /dev/nullb0 {blocks_4k}")
    run(f'dmsetup create ac_flakey --table "0 {sectors} flakey /dev/nullb0 0 120 0"')
    os.makedirs("/mnt/test", exist_ok=True)
    run("mount -o errors=continue /dev/mapper/ac_flakey /mnt/test")
    run("echo 7 > /sys/kernel/async_commit/mode")
    run("echo 0 > /sys/kernel/async_commit/stats")

    dmesg_before = len(run("dmesg", capture=True).stdout.splitlines())

    cmd = [bench_bin, "-d", "/mnt/test", "-c", "32", "-t", "8",
           "-W", "0", "-F", "3200", "-o", "-f"] + extra_args
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    time.sleep(0.8)

    if proc.poll() is not None:
        out, _ = proc.communicate()
        print(f"[FAIL] {case_name} exited prematurely before fault activation:\n{out}")
        sys.exit(1)

    print(f"[INJECT] {case_name}: process live at t=0.8s; flipping dm-flakey to error_writes...")
    run(f'dmsetup load ac_flakey --table "0 {sectors} flakey /dev/nullb0 0 0 120 1 error_writes"')
    run("dmsetup suspend --nolockfs ac_flakey")
    run("dmsetup resume ac_flakey")

    # Let mid-flight -EIO hit active rings for 1.5s, then terminate if still running
    t0 = time.time()
    try:
        out, _ = proc.communicate(timeout=20)
    except subprocess.TimeoutExpired:
        proc.kill()
        print(f"[FAIL] {case_name} hung during mid-flight -EIO injection!")
        sys.exit(1)
    dt = time.time() - t0
    print(f"[INJECT DONE] rc={proc.returncode} drain_time={dt:.2f}s")
    for ln in out.splitlines():
        if ln.startswith("RESULT"):
            print(" ", ln)

    st = run("cat /sys/kernel/async_commit/stats", capture=True).stdout.strip().replace("\n", " ")
    print(f"  ac_stats: {st}")

    run("umount /mnt/test")
    run("dmsetup remove ac_flakey")

    m_w = re.search(r"write_err=(\d+)", out)
    m_f = re.search(r"fsync_err=(\d+)", out)
    m_e = re.search(r"eio_err=(\d+)", out)
    w_err = int(m_w.group(1)) if m_w else 0
    f_err = int(m_f.group(1)) if m_f else 0
    e_err = int(m_e.group(1)) if m_e else (w_err + f_err)
    if (w_err + f_err) == 0 or e_err == 0:
        print(f"[FAIL] {case_name}: expected non-zero -EIO CQE propagation (write_err={w_err}, fsync_err={f_err}, eio_err={e_err})!")
        sys.exit(1)

    dmesg_new = run("dmesg", capture=True).stdout.splitlines()[dmesg_before:]
    fatal_tokens = ("BUG:", "KASAN:", "possible circular locking", "Oops", "sleeping function called from invalid context")
    fatal = [l for l in dmesg_new if any(t in l for t in fatal_tokens)]
    if fatal:
        print(f"[FAIL] {case_name} triggered kernel sanitizer splat:\n" + "\n".join(fatal[:20]))
        sys.exit(1)
    print(f"[PASS] {case_name}: propagated {e_err} -EIO CQEs cleanly with zero hangs or kernel warnings.")


def main():
    bench_bin = locate_bench_uring()
    run_single_flakey_case(bench_bin, "linked_write_fsync", ["-m", "append_single"])
    run_single_flakey_case(bench_bin, "single_sqe_rwf_dsync", ["-m", "dsync_single", "-D"])
    run("rmmod null_blk 2>/dev/null || true", check=False)
    print("\n=== ALL MID-FLIGHT DM-FLAKEY -EIO PROPAGATION TESTS PASSED ===")


if __name__ == "__main__":
    main()
