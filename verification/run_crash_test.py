#!/usr/bin/env python3
"""
run_crash_test.py - Real power-loss crash-consistency verification for AsyncCommit (mode=7)
using Linux dm-log-writes + kernel ext4 fast_commit/JBD2 replay + e2fsck -fn.
"""
import os
import struct
import subprocess
import sys
import time

WRITE_LOG_MAGIC = 0x6A736677736872
LOG_FLUSH_FLAG = 1 << 0
LOG_FUA_FLAG = 1 << 1
LOG_DISCARD_FLAG = 1 << 2
LOG_MARK_FLAG = 1 << 3

FS_MB = 256
FS_BLOCKS_4K = (FS_MB * 1024 * 1024) // 4096
FS_SECTORS_512 = FS_MB * 2048


def run(cmd, check=True, capture=False):
    if capture:
        return subprocess.run(cmd, shell=True, check=check, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return subprocess.run(cmd, shell=True, check=check)


def load_devices():
    run("umount /mnt/test 2>/dev/null || true", check=False)
    run("umount /mnt/replay 2>/dev/null || true", check=False)
    run("dmsetup remove ac_lw 2>/dev/null || true", check=False)
    run("rmmod null_blk 2>/dev/null || true", check=False)
    run("modprobe dm-log-writes")
    run("modprobe null_blk nr_devices=3 gb=1 irqmode=2 completion_nsec=10000 "
        "memory_backed=1 submit_queues=4 hw_queue_depth=256")
    time.sleep(0.3)
    os.makedirs("/mnt/test", exist_ok=True)
    os.makedirs("/mnt/replay", exist_ok=True)


def parse_log_entries(log_dev):
    entries = []
    flag_counts = {}
    with open(log_dev, "rb") as f:
        sb_raw = f.read(4096)
        magic, version, nr_entries, sectorsize = struct.unpack_from("<QQQI", sb_raw, 0)
        assert magic == WRITE_LOG_MAGIC, f"Bad magic: {hex(magic)}"
        assert version == 1, f"Bad version: {version}"
        print(f"[LOG] magic=OK version={version} nr_entries={nr_entries} sectorsize={sectorsize}")
        off = sectorsize
        for idx in range(nr_entries):
            f.seek(off)
            hdr = f.read(sectorsize)
            sector, nr_sectors, flags, data_len = struct.unpack_from("<QQQQ", hdr, 0)
            flag_counts[flags] = flag_counts.get(flags, 0) + 1
            off += sectorsize
            data_off = off
            if (flags & LOG_MARK_FLAG):
                pass
            elif data_len > 0:
                # Inline data occupies ALIGN(data_len, sectorsize) bytes
                off += ((data_len + sectorsize - 1) // sectorsize) * sectorsize
            elif not (flags & LOG_DISCARD_FLAG) and nr_sectors > 0:
                off += nr_sectors * sectorsize
            entries.append((idx, sector, nr_sectors, flags, data_off))
    print(f"[LOG] flag_counts={flag_counts}")
    return sectorsize, entries


def replay_range(log_f, target_f, sectorsize, entries, start_idx, end_idx):
    """Apply log entries [start_idx..end_idx] inclusive onto target_f."""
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


def test_workload(name, ac_mode, bench_args, num_points=50):
    print(f"\n==================== CRASH TEST: {name} (ac_mode={ac_mode}) ====================")
    load_devices()
    # Format 256 MiB ext4 (4 KiB blocks!) with fast_commit on /dev/nullb0
    run(f"mkfs.ext4 -F -q -b 4096 -O fast_commit /dev/nullb0 {FS_BLOCKS_4K}")
    # Snapshot pristine base image (256 MiB)
    run(f"dd if=/dev/nullb0 of=/tmp/crash_base.img bs=4M count={FS_MB // 4} iflag=direct status=none")
    # Zero log superblock
    run("dd if=/dev/zero of=/dev/nullb1 bs=4096 count=2 oflag=direct status=none")

    # Attach dm-log-writes wrapping first 256 MiB of /dev/nullb0
    run(f'dmsetup create ac_lw --table "0 {FS_SECTORS_512} log-writes /dev/nullb0 /dev/nullb1"')
    run("mount /dev/mapper/ac_lw /mnt/test")

    run(f"echo {ac_mode} > /sys/kernel/async_commit/mode")
    run("echo 0 > /sys/kernel/async_commit/stats")
    run(f"{os.environ.get('BENCH_URING', './bench_uring')} {bench_args}")
    st = run("cat /sys/kernel/async_commit/stats", capture=True).stdout.strip().replace("\n", " ")
    print(f"[WORKLOAD DONE] ac_stats: {st}")

    run("umount /mnt/test")
    run("dmsetup remove ac_lw")

    sectorsize, entries = parse_log_entries("/dev/nullb1")
    fua_indices = [e[0] for e in entries if e[3] & (LOG_FUA_FLAG | LOG_FLUSH_FLAG)]
    print(f"[LOG] total_entries={len(entries)} fua_or_flush_boundaries={len(fua_indices)}")

    # Print first 5 entries & any entry with unexpected data_len
    for e in entries[:5]:
        print(f"  sample entry: {e}")

    # Pick half FUA/FLUSH boundaries + half arbitrary mid-flight non-FUA points
    chosen = set()
    if fua_indices:
        step = max(1, len(fua_indices) // (num_points // 2))
        for i in range(0, len(fua_indices), step):
            chosen.add(("FUA", fua_indices[i]))
            if len(chosen) >= num_points // 2:
                break
    total_n = len(entries)
    step2 = max(1, total_n // (num_points // 2))
    for i in range(step2 // 2, total_n, step2):
        chosen.add(("MID", i))
        if len(chosen) >= num_points:
            break
    chosen_sorted = sorted(chosen, key=lambda x: x[1])

    # Clear dmesg marker check
    dmesg_before = len(run("dmesg", capture=True).stdout.splitlines())
    passed = 0
    fua_pass = 0
    mid_pass = 0
    prev_single_size = 0

    prev_idx = -1
    with open("/dev/nullb1", "rb") as log_f, open("/tmp/crash_base.img", "r+b", buffering=0) as cur_f:
        for kind, c_idx in chosen_sorted:
            # Incrementally advance /tmp/crash_base.img from prev_idx+1 .. c_idx (O(N) total!)
            replay_range(log_f, cur_f, sectorsize, entries, prev_idx + 1, c_idx)
            prev_idx = c_idx
            # Snapshot exact pre-mount crash state onto /dev/nullb2 (bypass & flush page cache!)
            run(f"dd if=/tmp/crash_base.img of=/dev/nullb2 bs=4M count={FS_MB // 4} oflag=direct status=none")
            run("blockdev --flushbufs /dev/nullb2")

            # Mount to trigger REAL Linux 7.3.9 ext4 fast_commit + JBD2 crash recovery
            mres = run("mount /dev/nullb2 /mnt/replay", check=False, capture=True)
            if mres.returncode != 0:
                print(f"[FAIL] mount failed at {kind} entry #{c_idx} (passed={passed}): {mres.stdout}")
                for k in range(max(0, c_idx - 5), min(len(entries), c_idx + 3)):
                    print(f"  entry[{k}]={entries[k]}")
                return False

            # Check monotonic growth on FUA boundaries for append_single
            single_path = "/mnt/replay/bench_single.dat"
            if kind == "FUA" and os.path.exists(single_path):
                sz = os.path.getsize(single_path)
                if sz < prev_single_size:
                    print(f"[FAIL] Non-monotonic size at FUA #{c_idx}: {sz} < {prev_single_size}")
                    return False
                prev_single_size = sz

            run("umount /mnt/replay")

            # Strict e2fsck -fn check after recovery
            fres = run("e2fsck -fn /dev/nullb2", check=False, capture=True)
            if fres.returncode != 0:
                print(f"[FAIL] e2fsck failed at {kind} entry #{c_idx}:\n{fres.stdout}")
                return False

            passed += 1
            if kind == "FUA":
                fua_pass += 1
            else:
                mid_pass += 1

    dmesg_lines = run("dmesg", capture=True).stdout.splitlines()[dmesg_before:]
    bad_dmesg = [l for l in dmesg_lines if any(k in l for k in ("EXT4-fs error", "JBD2:", "BUG:", "WARNING:", "Oops", "Call Trace"))]
    print(f"[PASS] {name}: {passed}/{len(chosen_sorted)} crash slices PASSED "
          f"(FUA={fua_pass}, MID-FLIGHT={mid_pass}), max_recovered_single_sz={prev_single_size}, "
          f"bad_dmesg={len(bad_dmesg)}")
    if bad_dmesg:
        print("DMESG ISSUES:\n" + "\n".join(bad_dmesg[:20]))
        return False
    return True


if __name__ == "__main__":
    t0 = time.time()
    ok0 = test_workload("control_append_single_c64_mode0", 0,
                        "-d /mnt/test -m append_single -c 64 -t 1 -W 0 -F 64 -o -f",
                        num_points=30)
    ok1 = test_workload("append_single_c64_mode7", 7,
                        "-d /mnt/test -m append_single -c 64 -t 1 -W 0 -F 64 -o -f",
                        num_points=50)
    ok2 = test_workload("append_multi_c32_mode7", 7,
                        "-d /mnt/test -m append_multi -c 32 -t 1 -W 0 -F 64 -o -f",
                        num_points=50)
    run("rm -f /tmp/crash_base.img", check=False)
    print(f"\n=== SUMMARY: mode0={ok0} mode7_single={ok1} mode7_multi={ok2} ({time.time() - t0:.1f}s) ===")
    if not (ok0 and ok1 and ok2):
        sys.exit(1)
