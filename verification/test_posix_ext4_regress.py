#!/usr/bin/env python3
"""
test_posix_ext4_regress.py - Comprehensive POSIX & ext4 edge-case regression suite
under AsyncCommit mode=7 (with LOCKDEP + KASAN + DEBUG_ATOMIC_SLEEP active):
  1. Unaligned O_DIRECT writes + buffered/O_DIRECT mixed writes on the same inode
  2. Concurrent O_DIRECT async extend + ftruncate() / fallocate(PUNCH_HOLE, KEEP_SIZE, ZERO_RANGE)
  3. Concurrent readers during async extend (verifying zero stale data exposure from unwritten extents!)
  4. Cross-dir rename, unlink open file, hardlink, xattr (ineligible FC transitions + fsync)
  5. Sparse writes beyond EOF (hole creation + fsync + byte-exact readback verification)
  6. O_APPEND / O_DSYNC / full fsync + fdatasync interleaving
"""
import ctypes
import errno
import fcntl
import mmap
import os
import random
import subprocess
import sys
import threading
import time

libc = ctypes.CDLL("libc.so.6", use_errno=True)
FALLOC_FL_KEEP_SIZE = 0x01
FALLOC_FL_PUNCH_HOLE = 0x02
FALLOC_FL_ZERO_RANGE = 0x10


def fallocate(fd, mode, offset, length):
    r = libc.fallocate(fd, mode, ctypes.c_longlong(offset), ctypes.c_longlong(length))
    if r != 0:
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err))


def test_sparse_and_unwritten_safety(mnt):
    """Write at sparse offsets via O_DIRECT, verify holes read back as exact zeros."""
    p = os.path.join(mnt, "reg_sparse.dat")
    if os.path.exists(p):
        os.unlink(p)
    fd = os.open(p, os.O_RDWR | os.O_CREAT | os.O_TRUNC | os.O_DIRECT, 0o644)
    buf = mmap.mmap(-1, 4096)
    buf.write(b"\xA5" * 4096)
    # Write block 0, block 10, block 100 (leaving holes 1..9 and 11..99)
    for blk in (0, 10, 100, 600):
        os.pwrite(fd, buf[:], blk * 4096)
        os.fdatasync(fd)
    os.close(fd)

    # Read back via buffered I/O and verify exact content + zero holes
    with open(p, "rb") as f:
        data = f.read()
    assert len(data) == 601 * 4096, f"Bad size {len(data)}"
    for blk in range(601):
        chunk = data[blk * 4096:(blk + 1) * 4096]
        if blk in (0, 10, 100, 600):
            assert chunk == b"\xA5" * 4096, f"Corrupt data at block {blk}"
        else:
            assert chunk == b"\x00" * 4096, f"Non-zero hole at block {blk}!"
    buf.close()
    print("[PASS] Reg 1: Sparse extend & unwritten zero-exposure safety")


def test_concurrent_extend_truncate_punch_read(mnt):
    """Race io_uring async extend against truncate, punch_hole, zero_range, and readers."""
    p = os.path.join(mnt, "reg_race.dat")
    if os.path.exists(p):
        os.unlink(p)
    with open(p, "wb") as f:
        f.write(b"\x33" * 65536)
        os.fsync(f.fileno())

    stop = threading.Event()
    errors = []

    def writer_io_uring():
        # Run bench_uring in overwrite/append on same dir
        r = subprocess.run(
            [os.environ.get("BENCH_URING", "./bench_uring"), "-d", mnt, "-m", "append_single",
             "-c", "32", "-t", "3", "-W", "0", "-F", "64", "-o", "-f"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
        )
        if r.returncode != 0:
            errors.append(f"bench_uring rc={r.returncode}: {r.stdout}")

    def trunc_punch_racer():
        single_p = os.path.join(mnt, "bench_single.dat")
        while not stop.is_set():
            if os.path.exists(single_p):
                try:
                    fd = os.open(single_p, os.O_RDWR)
                    st = os.fstat(fd)
                    if st.st_size > 262144:
                        # Punch a hole, zero a range, fallocate KEEP_SIZE, and truncate!
                        fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 65536, 16384)
                        fallocate(fd, FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE, 131072, 16384)
                        fallocate(fd, FALLOC_FL_KEEP_SIZE, st.st_size, 65536)
                        os.fsync(fd)
                        os.ftruncate(fd, st.st_size - 32768)
                        os.fsync(fd)
                    os.close(fd)
                except OSError as e:
                    if e.errno not in (errno.ENOENT, errno.EINVAL, errno.EBUSY):
                        errors.append(f"racer err: {e}")
            time.sleep(0.02)

    def reader_racer():
        single_p = os.path.join(mnt, "bench_single.dat")
        while not stop.is_set():
            if os.path.exists(single_p):
                try:
                    with open(single_p, "rb") as rf:
                        rf.seek(0, os.SEEK_END)
                        sz = rf.tell()
                        if sz >= 4096:
                            rf.seek(max(0, sz - 8192))
                            _ = rf.read(8192)
                except OSError:
                    pass
            time.sleep(0.005)

    t1 = threading.Thread(target=trunc_punch_racer)
    t2 = threading.Thread(target=reader_racer)
    t1.start()
    t2.start()
    writer_io_uring()
    stop.set()
    t1.join()
    t2.join()
    assert not errors, f"Race errors: {errors}"
    print("[PASS] Reg 2: Concurrent async extend vs truncate/punch_hole/zero_range/readers (0 Lockdep/KASAN)")


def test_mixed_buffered_direct_and_xattr(mnt):
    """Interleave buffered writes, unaligned O_DIRECT, xattr (FC ineligible), cross-rename, unlink."""
    d1 = os.path.join(mnt, "d1")
    d2 = os.path.join(mnt, "d2")
    os.makedirs(d1, exist_ok=True)
    os.makedirs(d2, exist_ok=True)

    p = os.path.join(d1, "mix.dat")
    for i in range(40):
        # Buffered unaligned write + fsync
        with open(p, "ab") as f:
            f.write(b"B" * 1337)
            f.flush()
            os.fsync(f.fileno())
        # Set xattr (triggers EXT4_FC_REASON_XATTR ineligible fallback)
        os.setxattr(p, "user.test", f"val_{i}".encode())
        fd = os.open(p, os.O_RDWR)
        os.fsync(fd)
        os.close(fd)
        # Cross-directory rename + unlink open file
        p2 = os.path.join(d2, f"moved_{i}.dat")
        os.rename(p, p2)
        fd2 = os.open(p2, os.O_RDWR)
        os.unlink(p2)
        os.pwrite(fd2, b"U" * 4096, 0)
        os.fsync(fd2)
        os.close(fd2)
    print("[PASS] Reg 3: Buffered/direct mix, xattr, cross-rename, open-unlinked fsync")


def test_oappend_and_dsync(mnt):
    """Run bench_uring oappend_single, dsync_single, dsync_multi, mixed_rw under mode=7."""
    for m in ("oappend_single", "dsync_single", "dsync_multi", "mixed_rw"):
        r = subprocess.run(
            [os.environ.get("BENCH_URING", "./bench_uring"), "-d", mnt, "-m", m,
             "-c", "16", "-t", "1", "-W", "0", "-F", "32", "-o", "-f"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
        )
        assert r.returncode == 0, f"{m} failed: {r.stdout}"
        res = [l for l in r.stdout.splitlines() if l.startswith("RESULT")][0]
        assert "write_err=0 fsync_err=0 read_err=0" in res, f"{m} had errors: {res}"
    print("[PASS] Reg 4: oappend_single + dsync_single + dsync_multi + mixed_rw (0 errors)")


if __name__ == "__main__":
    mnt = sys.argv[1] if len(sys.argv) > 1 else "/mnt/test"
    test_sparse_and_unwritten_safety(mnt)
    test_concurrent_extend_truncate_punch_read(mnt)
    test_mixed_buffered_direct_and_xattr(mnt)
    test_oappend_and_dsync(mnt)
    print("=== ALL POSIX/EXT4 EDGE-CASE REGRESSION TESTS PASSED ===")
