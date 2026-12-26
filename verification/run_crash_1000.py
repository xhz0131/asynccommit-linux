#!/usr/bin/env python3
"""
run_crash_1000.py - Power-Loss Crash-Consistency Replay Harness (dm-log-writes)
for Unified AsyncCommit Linux 7.3.9 across ext4 (fast_commit/JBD2) and XFS:

  ext4 suites (1,000 slices by default, mode=7):
    1. append_single_c64          -> 350 slices (175 FUA + 175 MID-FLIGHT)
    2. append_multi_c32           -> 350 slices (175 FUA + 175 MID-FLIGHT)
    3. mixed_meta_rename_unlink   -> 300 slices (150 FUA + 150 MID-FLIGHT; verifies
                                     completion-time EXT4_MF_FC_INELIGIBLE fence)

  XFS suites (500 slices by default, mode=15):
    4. xfs_append_single_c64      -> 200 slices (100 FUA + 100 MID-FLIGHT)
    5. xfs_dsync_multi_c32        -> 200 slices (100 FUA + 100 MID-FLIGHT)
    6. xfs_mixed_meta_rename      -> 100 slices ( 50 FUA +  50 MID-FLIGHT)

Usage examples:
  python3 run_crash_1000.py --suite all           # Run all 1,500 ext4 + XFS slices
  python3 run_crash_1000.py --suite ext4          # Run 1,000 ext4 slices (mode=7)
  python3 run_crash_1000.py --suite xfs           # Run 500 XFS slices (mode=15)
  python3 run_crash_1000.py --suite mixed_meta --mode 7   # Verify fence under AsyncCommit
  python3 run_crash_1000.py --suite mixed_meta --mode 0   # Vanilla Linux 7.3.9 baseline control
"""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
import time

WRITE_LOG_MAGIC = 0x6A736677736872
LOG_FLUSH_FLAG = 1 << 0
LOG_FUA_FLAG = 1 << 1
LOG_DISCARD_FLAG = 1 << 2
LOG_MARK_FLAG = 1 << 3

# 320 MiB satisfies modern mkfs.xfs (>= 300 MiB minimum on xfsprogs 5.19+/6.x)
# as well as ext4 fast_commit while keeping per-slice dd replay fast.
FS_MB = 320
FS_BLOCKS_4K = (FS_MB * 1024 * 1024) // 4096
FS_SECTORS_512 = FS_MB * 2048


def run(cmd, check=True, capture=False):
    if capture:
        return subprocess.run(cmd, shell=True, check=check, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return subprocess.run(cmd, shell=True, check=check)


def locate_bench_uring(explicit_path=None):
    script_dir = Path(__file__).resolve().parent
    candidates = []
    if explicit_path:
        candidates.append(Path(explicit_path))
    if os.environ.get("BENCH_URING"):
        candidates.append(Path(os.environ["BENCH_URING"]))
    candidates.extend([
        script_dir / "bench_uring",
        script_dir.parent / "benchmarks" / "bench_uring",
        Path(os.environ.get("ASYNCCOMMIT_DIR", ".")) / "bench_uring",
    ])
    for c in candidates:
        if c.is_file() and os.access(c, os.X_OK):
            return str(c)
    # Attempt on-the-fly build if source exists
    for src in [script_dir.parent / "benchmarks" / "bench_uring.c",
                script_dir / "bench_uring.c",
                Path(os.environ.get("ASYNCCOMMIT_DIR", ".")) / "bench_uring.c"]:
        if src.is_file():
            out_bin = src.parent / "bench_uring"
            print(f"[INFO] Compiling {src} -> {out_bin}")
            run(f'gcc -O2 -Wall -Wextra -pthread -o "{out_bin}" "{src}" -luring')
            return str(out_bin)
    raise FileNotFoundError(
        "Could not locate bench_uring binary; pass --bench /path/to/bench_uring"
    )


def load_devices():
    run("umount /mnt/test 2>/dev/null || true", check=False)
    run("umount /mnt/replay 2>/dev/null || true", check=False)
    run("dmsetup remove ac_lw 2>/dev/null || true", check=False)
    run("rmmod null_blk 2>/dev/null || true", check=False)
    run("modprobe dm-log-writes")
    run("modprobe null_blk nr_devices=3 gb=2 irqmode=2 completion_nsec=10000 "
        "memory_backed=1 submit_queues=4 hw_queue_depth=256")
    time.sleep(0.3)
    os.makedirs("/mnt/test", exist_ok=True)
    os.makedirs("/mnt/replay", exist_ok=True)


def parse_log_entries(log_dev):
    entries = []
    with open(log_dev, "rb") as f:
        sb_raw = f.read(4096)
        magic, version, nr_entries, sectorsize = struct.unpack_from("<QQQI", sb_raw, 0)
        assert magic == WRITE_LOG_MAGIC and version == 1, (
            f"Unexpected dm-log-writes header: magic={hex(magic)} version={version}"
        )
        off = sectorsize
        for idx in range(nr_entries):
            f.seek(off)
            hdr = f.read(sectorsize)
            sector, nr_sectors, flags, data_len = struct.unpack_from("<QQQQ", hdr, 0)
            off += sectorsize
            data_off = off
            if flags & LOG_MARK_FLAG:
                pass
            elif data_len > 0:
                off += ((data_len + sectorsize - 1) // sectorsize) * sectorsize
            elif not (flags & LOG_DISCARD_FLAG) and nr_sectors > 0:
                off += nr_sectors * sectorsize
            entries.append((idx, sector, nr_sectors, flags, data_off))
    return sectorsize, entries


def replay_range(log_f, target_f, sectorsize, entries, start_idx, end_idx):
    for idx in range(start_idx, end_idx + 1):
        _, sector, nr_sectors, flags, data_off = entries[idx]
        if flags & LOG_MARK_FLAG:
            continue
        if flags & LOG_DISCARD_FLAG:
            if nr_sectors > 0:
                target_f.seek(sector * sectorsize)
                target_f.write(b"\x00" * (nr_sectors * sectorsize))
            continue
        if nr_sectors > 0:
            nbytes = nr_sectors * sectorsize
            log_f.seek(data_off)
            buf = log_f.read(nbytes)
            target_f.seek(sector * sectorsize)
            target_f.write(buf)
    target_f.flush()
    os.fsync(target_f.fileno())


def make_mixed_meta_workload(bench_bin):
    def _workload():
        """Concurrent io_uring append_multi + background cross-dir rename/unlink/fsync storm."""
        bg = subprocess.Popen(
            [bench_bin, "-d", "/mnt/test", "-m", "append_multi",
             "-c", "16", "-t", "2", "-W", "0", "-F", "48", "-o", "-f"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
        )
        os.makedirs("/mnt/test/meta_a", exist_ok=True)
        os.makedirs("/mnt/test/meta_b", exist_ok=True)
        for i in range(60):
            p1 = f"/mnt/test/meta_a/f_{i}.tmp"
            p2 = f"/mnt/test/meta_b/f_{i}.dat"
            with open(p1, "wb") as wf:
                wf.write(b"M" * 4096)
                wf.flush()
                os.fsync(wf.fileno())
            # Cross-dir rename triggers EXT4_FC_REASON_CROSS_RENAME (EXT4_MF_FC_INELIGIBLE) on ext4
            os.rename(p1, p2)
            if i >= 5:
                old_p = f"/mnt/test/meta_b/f_{i-5}.dat"
                if os.path.exists(old_p):
                    os.unlink(old_p)
            if bg.poll() is not None:
                break
        out, _ = bg.communicate()
        for ln in out.splitlines():
            if ln.startswith("RESULT"):
                print("  [mixed_meta bench]", ln)
    return _workload


def run_crash_suite(name, fs_type, ac_mode, workload_fn, num_points):
    print(f"\n=== CRASH SUITE: {name} [fs={fs_type}, mode={ac_mode}, target={num_points} slices] ===")
    load_devices()
    if fs_type == "ext4":
        run(f"mkfs.ext4 -F -q -b 4096 -O fast_commit /dev/nullb0 {FS_BLOCKS_4K}")
    elif fs_type == "xfs":
        run(f"mkfs.xfs -f -q -d size={FS_MB}m /dev/nullb0")
    else:
        raise ValueError(f"Unsupported fs_type: {fs_type}")

    run(f"dd if=/dev/nullb0 of=/tmp/crash_base.img bs=4M count={FS_MB // 4} iflag=direct status=none")
    run("dd if=/dev/zero of=/dev/nullb1 bs=4096 count=2 oflag=direct status=none")
    run(f'dmsetup create ac_lw --table "0 {FS_SECTORS_512} log-writes /dev/nullb0 /dev/nullb1"')
    run("mount /dev/mapper/ac_lw /mnt/test")
    if os.path.exists("/sys/kernel/async_commit/mode"):
        run(f"echo {ac_mode} > /sys/kernel/async_commit/mode")
        run("echo 0 > /sys/kernel/async_commit/stats")

    workload_fn()
    if os.path.exists("/sys/kernel/async_commit/stats"):
        st = run("cat /sys/kernel/async_commit/stats", capture=True).stdout.strip().replace("\n", " ")
        print(f"  ac_stats: {st}")

    run("umount /mnt/test")
    run("dmsetup remove ac_lw")

    sectorsize, entries = parse_log_entries("/dev/nullb1")
    fua_indices = [e[0] for e in entries if (e[3] & (LOG_FUA_FLAG | LOG_FLUSH_FLAG)) and (e[2] > 0 or (e[3] & LOG_FLUSH_FLAG))]
    total_n = len(entries)
    print(f"  log entries={total_n}, fua_or_flush_boundaries={len(fua_indices)}")

    chosen = {}
    want_fua = num_points // 2
    if fua_indices:
        for k in range(want_fua):
            idx = fua_indices[(k * len(fua_indices)) // max(1, want_fua)]
            chosen[idx] = "FUA"
    want_mid = num_points - len(chosen)
    if total_n > 2:
        for k in range(want_mid):
            idx = min(total_n - 1, 1 + ((k * (total_n - 2)) // max(1, want_mid)))
            if idx not in chosen:
                chosen[idx] = "MID"
    chosen_sorted = sorted(chosen.items())

    dmesg_before = len(run("dmesg", capture=True).stdout.splitlines())
    passed = fua_pass = mid_pass = 0
    prev_single_size = 0
    prev_idx = -1
    t0 = time.time()

    with open("/dev/nullb1", "rb") as log_f, open("/tmp/crash_base.img", "r+b", buffering=0) as cur_f:
        for c_idx, kind in chosen_sorted:
            replay_range(log_f, cur_f, sectorsize, entries, prev_idx + 1, c_idx)
            prev_idx = c_idx
            run(f"dd if=/tmp/crash_base.img of=/dev/nullb2 bs=4M count={FS_MB // 4} oflag=direct status=none")
            run("blockdev --flushbufs /dev/nullb2")

            mres = run("mount /dev/nullb2 /mnt/replay", check=False, capture=True)
            if mres.returncode != 0:
                print(f"[FAIL] {name}: mount recovery failed at {kind} #{c_idx} (passed={passed}): {mres.stdout}")
                sys.exit(1)

            single_path = "/mnt/replay/bench_single.dat"
            if kind == "FUA" and os.path.exists(single_path):
                sz = os.path.getsize(single_path)
                if sz < prev_single_size:
                    print(f"[FAIL] {name}: non-monotonic size at FUA #{c_idx}: {sz} < {prev_single_size}")
                    sys.exit(1)
                prev_single_size = sz

            run("umount /mnt/replay")
            if fs_type == "ext4":
                fres = run("e2fsck -fn /dev/nullb2", check=False, capture=True)
            else:
                fres = run("xfs_repair -n /dev/nullb2", check=False, capture=True)
            if fres.returncode != 0:
                checker = "e2fsck" if fs_type == "ext4" else "xfs_repair"
                print(f"[FAIL] {name}: {checker} failed at {kind} #{c_idx}:\n{fres.stdout}")
                if fs_type == "ext4":
                    print(f"=== FORENSIC DEBUGFS DUMP FOR {name} AT {kind} #{c_idx} ===")
                    sb_dump = run("debugfs -R 'stats' /dev/nullb2 | grep -E 'Orphan|Inode count|Free inodes|First orphan'",
                                  check=False, capture=True).stdout
                    print(sb_dump.strip())
                    for m_ino in set(struct_inos := [tok.strip(".,:") for tok in fres.stdout.split() if tok.strip(".,:").isdigit()]):
                        if 1 < int(m_ino) < 100000:
                            st_out = run(f"debugfs -R 'stat <{m_ino}>' /dev/nullb2", check=False, capture=True).stdout
                            print(f"--- debugfs stat <{m_ino}> ---\n{st_out.strip()}")
                    ld_out = run("debugfs -R 'logdump -a' /dev/nullb2 | tail -n 60", check=False, capture=True).stdout
                    print(f"--- debugfs logdump tail ---\n{ld_out.strip()}")
                sys.exit(1)

            passed += 1
            if kind == "FUA":
                fua_pass += 1
            else:
                mid_pass += 1
            if passed % 100 == 0:
                print(f"  progress: {passed}/{len(chosen_sorted)} passed ({time.time()-t0:.1f}s)")

    dmesg_new = run("dmesg", capture=True).stdout.splitlines()[dmesg_before:]
    bad_tokens = (
        "EXT4-fs error", "JBD2:", "Corruption", "Internal error", "Filesystem shutdown",
        "BUG:", "WARNING:", "KASAN:", "possible circular locking", "Oops", "Call Trace"
    )
    bad = [l for l in dmesg_new if any(k in l for k in bad_tokens)]
    print(f"[PASS] {name}: {passed}/{len(chosen_sorted)} slices PASSED "
          f"(FUA={fua_pass}, MID={mid_pass}) in {time.time()-t0:.1f}s, bad_dmesg={len(bad)}")
    if bad:
        print("DMESG ISSUES:\n" + "\n".join(bad[:20]))
        sys.exit(1)
    return passed


def main():
    parser = argparse.ArgumentParser(description="AsyncCommit dm-log-writes crash-replay suite (ext4 & XFS)")
    parser.add_argument("--suite", choices=["all", "ext4", "xfs", "mixed_meta"], default="all",
                        help="Which crash-replay suite(s) to execute (default: all)")
    parser.add_argument("--mode", type=int, default=None,
                        help="Override /sys/kernel/async_commit/mode (default: 7 for ext4, 15 for XFS)")
    parser.add_argument("--bench", type=str, default=None,
                        help="Path to bench_uring binary")
    args = parser.parse_args()

    bench_bin = locate_bench_uring(args.bench)
    print(f"[INFO] Using bench_uring: {bench_bin}")

    ext4_mode = args.mode if args.mode is not None else 7
    xfs_mode = args.mode if args.mode is not None else 15

    t_all = time.time()
    total = 0

    if args.suite in ("all", "ext4"):
        total += run_crash_suite(
            f"ext4_append_single_c64_mode{ext4_mode}",
            "ext4",
            ext4_mode,
            lambda: run(f'"{bench_bin}" -d /mnt/test -m append_single -c 64 -t 1 -W 0 -F 64 -o -f'),
            350,
        )
        total += run_crash_suite(
            f"ext4_append_multi_c32_mode{ext4_mode}",
            "ext4",
            ext4_mode,
            lambda: run(f'"{bench_bin}" -d /mnt/test -m append_multi -c 32 -t 1 -W 0 -F 64 -o -f'),
            350,
        )
        total += run_crash_suite(
            f"ext4_mixed_meta_rename_unlink_mode{ext4_mode}",
            "ext4",
            ext4_mode,
            make_mixed_meta_workload(bench_bin),
            300,
        )
    elif args.suite == "mixed_meta":
        total += run_crash_suite(
            f"ext4_mixed_meta_rename_unlink_mode{ext4_mode}",
            "ext4",
            ext4_mode,
            make_mixed_meta_workload(bench_bin),
            300,
        )

    if args.suite in ("all", "xfs"):
        total += run_crash_suite(
            f"xfs_append_single_c64_mode{xfs_mode}",
            "xfs",
            xfs_mode,
            lambda: run(f'"{bench_bin}" -d /mnt/test -m append_single -c 64 -t 1 -W 0 -F 64 -o -f'),
            200,
        )
        total += run_crash_suite(
            f"xfs_dsync_multi_c32_mode{xfs_mode}",
            "xfs",
            xfs_mode,
            lambda: run(f'"{bench_bin}" -d /mnt/test -m dsync_multi -c 32 -t 1 -W 0 -F 64 -o -f -D'),
            200,
        )
        total += run_crash_suite(
            f"xfs_mixed_meta_rename_unlink_mode{xfs_mode}",
            "xfs",
            xfs_mode,
            make_mixed_meta_workload(bench_bin),
            100,
        )

    run("rm -f /tmp/crash_base.img", check=False)
    print(f"\n=== ALL {total} REAL POWER-LOSS CRASH SLICES PASSED (0 ERRORS) IN {time.time()-t_all:.1f}s ===")


if __name__ == "__main__":
    main()
