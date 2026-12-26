#!/usr/bin/env python3
import struct, subprocess

# Find journal inode 8 first block via debugfs
out = subprocess.check_output(["debugfs", "-R", "blocks <8>", "/dev/nullb2"], text=True).strip()
jsb_blk = int(out.split()[0])
jsb_sec = jsb_blk * 8
print(f"Journal superblock: block={jsb_blk} sector={jsb_sec} byte_off={jsb_blk*4096}")

with open("/dev/nullb2", "rb") as f:
    f.seek(jsb_blk * 4096)
    raw = f.read(64)
print("nullb2 JSB first 64B:", raw.hex())

with open("/dev/nullb1", "rb") as f:
    sb = f.read(512)
    magic, ver, nr, ssz = struct.unpack_from("<QQQI", sb, 0)
    print(f"log: nr={nr} ssz={ssz}")
    off = ssz
    hits = 0
    for i in range(min(nr, 4000)):
        f.seek(off)
        hdr = f.read(ssz)
        sec, nsec, fl, dlen = struct.unpack_from("<QQQQ", hdr, 0)
        off += ssz
        doff = off
        if fl & 8:
            pass
        elif dlen > 0:
            off += ((dlen + ssz - 1) // ssz) * ssz
        elif not (fl & 4) and nsec > 0:
            off += nsec * ssz
        if sec <= jsb_sec < sec + max(nsec, 1):
            f.seek(doff)
            d = f.read(32)
            print(f"  HIT entry[{i}]: sec={sec} nsec={nsec} fl={fl} dlen={dlen} head={d.hex()}")
            hits += 1
            if hits >= 10:
                break
