#!/usr/bin/env bash
set -euo pipefail

PART="/dev/nvme0n1p1"
MNT="/mnt/nvme_test"
OUT="${DATA_DIR:-.}/nvme_stageB_scaling.txt"
ROOT="${ASYNCCOMMIT_DIR:-$(pwd)}"

: > "$OUT"
echo "=== STAGE B: REAL LOCAL NVME 1-16 CORE SCALING ===" | tee -a "$OUT"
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
}

for JR in 1 2 4 8 16; do
    for FS in ext4_fc xfs; do
        for MODE in overwrite_multi append_multi; do
            for AC in 0 15; do
                for tr in 1 2 3; do
                    mount_fs "$FS"
                    echo "$AC" > /sys/kernel/async_commit/mode
                    echo 0 > /sys/kernel/async_commit/stats
                    echo "=== NVME_SCALE jobs=${JR} fs=${FS} mode=${MODE} ac=${AC} conc=64 trial=${tr} ===" | tee -a "$OUT"
                    "${ROOT}/bench_uring" -d "$MNT" -j "$JR" -m "$MODE" -c 64 -t 3 -W 1 -F 0 -o -f | tee -a "$OUT"
                    cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
                done
            done
        done
    done
    # Also Single-SQE RWF_DSYNC scaling on ext4_fc
    for AC in 0 15; do
        for tr in 1 2 3; do
            mount_fs "ext4_fc"
            echo "$AC" > /sys/kernel/async_commit/mode
            echo 0 > /sys/kernel/async_commit/stats
            echo "=== NVME_SCALE jobs=${JR} fs=ext4_fc mode=dsync_multi ac=${AC} conc=64 trial=${tr} ===" | tee -a "$OUT"
            "${ROOT}/bench_uring" -d "$MNT" -j "$JR" -m dsync_multi -c 64 -t 3 -W 1 -F 0 -o -f -D | tee -a "$OUT"
            cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
        done
    done
done

umount "$MNT" 2>/dev/null || true
echo "=== STAGE B COMPLETE ===" | tee -a "$OUT"
