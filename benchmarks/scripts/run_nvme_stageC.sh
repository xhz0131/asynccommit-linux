#!/usr/bin/env bash
set -euo pipefail

PART="/dev/nvme0n1p1"
MNT="/mnt/nvme_test"
OUT="${DATA_DIR:-.}/nvme_stageC_rocksdb.txt"
ROOT="${ASYNCCOMMIT_DIR:-$(pwd)}"

: > "$OUT"
echo "=== STAGE C: REAL UPSTREAM ROCKSDB 8.9.1 ON LOCAL NVME ===" | tee -a "$OUT"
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

for FS in ext4_fc xfs; do
    for CFG in "1 16" "16 2"; do
        read -r NDBS TPD <<< "$CFG"
        for WALMODE in uring_link uring_dsync posix; do
            for AC in 0 15; do
                [ "$WALMODE" = "posix" ] && [ "$AC" -eq 15 ] && continue
                for tr in 1 2 3; do
                    mount_fs "$FS"
                    echo "$AC" > /sys/kernel/async_commit/mode
                    echo 0 > /sys/kernel/async_commit/stats
                    echo "=== NVME_ROCKSDB fs=${FS} dbs=${NDBS} tpd=${TPD} wal=${WALMODE} ac=${AC} trial=${tr} ===" | tee -a "$OUT"
                    "${ROOT}/real_apps/rocksdb_ycsb_uring" -d "$MNT/rdb" -b "$WALMODE" -I "$NDBS" -c "$TPD" -t 5 | tee -a "$OUT"
                    cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
                done
            done
        done
    done
done

umount "$MNT" 2>/dev/null || true
echo "=== STAGE C COMPLETE ===" | tee -a "$OUT"
