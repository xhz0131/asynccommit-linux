#!/usr/bin/env bash
set -euo pipefail

DEV="/dev/nvme0n1"
PART="${DEV}p1"
MNT="/mnt/nvme_m0"
OUT="${DATA_DIR:-.}/nvme_stageF_rocksdb_coloc.txt"
ROOT="${ASYNCCOMMIT_DIR:-$(pwd)}"

: > "$OUT"
echo "=== STAGE F: ROCKSDB MIXED R/W + STORAGE-COMPUTE CO-LOCATION ===" | tee -a "$OUT"
mkdir -p "$MNT"

mount_fs() {
    local fs="$1"
    umount "$MNT" 2>/dev/null || true
    if [ "$fs" = "ext4_fc" ]; then
        mkfs.ext4 -q -F -E nodiscard -b 4096 -O fast_commit "$PART"
    else
        mkfs.xfs -q -f -K "$PART"
    fi
    mount "$PART" "$MNT"
    mkdir -p "$MNT/rdb"
}

echo 0 > /sys/kernel/async_commit/prealloc_blks
echo 1 > /sys/kernel/async_commit/trim_enable

echo "=== PART F1: MIXED READ/WRITE (YCSB-A 50R/50U & 20R/80U, 16 DBs, Compaction Active) ===" | tee -a "$OUT"
for FS in ext4_fc xfs; do
    for RPCT in 50 20; do
        for WAL in posix uring_link uring_dsync; do
            for AC in 0 15; do
                [ "$WAL" = "posix" ] && [ "$AC" -eq 15 ] && continue
                for tr in 1 2 3; do
                    mount_fs "$FS"
                    echo "$AC" > /sys/kernel/async_commit/mode
                    echo 0 > /sys/kernel/async_commit/stats
                    echo "=== F1_MIXED fs=${FS} read_pct=${RPCT} wal=${WAL} ac=${AC} trial=${tr} ===" | tee -a "$OUT"
                    "${ROOT}/real_apps/rocksdb_ycsb_uring" -d "$MNT/rdb" -b "$WAL" -I 16 -c 2 -r "$RPCT" -K 20000 -w 8 -t 8 | tee -a "$OUT"
                done
            done
        done
    done
done

echo "=== PART F2: STORAGE-COMPUTE CO-LOCATION DIVIDEND (16-DB RocksDB + 8/16 LZ4+CRC32C Compute Threads) ===" | tee -a "$OUT"
for FS in ext4_fc xfs; do
    for CTHR in 8 16; do
        for WAL in posix uring_link uring_dsync; do
            for AC in 0 15; do
                [ "$WAL" = "posix" ] && [ "$AC" -eq 15 ] && continue
                for tr in 1 2 3; do
                    mount_fs "$FS"
                    echo "$AC" > /sys/kernel/async_commit/mode
                    echo 0 > /sys/kernel/async_commit/stats
                    echo "=== F2_COLOC fs=${FS} comp_thr=${CTHR} wal=${WAL} ac=${AC} trial=${tr} ===" | tee -a "$OUT"
                    "${ROOT}/real_apps/rocksdb_ycsb_uring" -d "$MNT/rdb" -b "$WAL" -I 16 -c 2 -r 0 -w 16 -C "$CTHR" -t 8 | tee -a "$OUT"
                done
            done
        done
    done
done

umount "$MNT" 2>/dev/null || true
echo "=== STAGE F COMPLETE ===" | tee -a "$OUT"
