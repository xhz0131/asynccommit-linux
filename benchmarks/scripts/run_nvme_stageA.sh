#!/usr/bin/env bash
set -euo pipefail

DEV="/dev/nvme0n1"
PART="/dev/nvme0n1p1"
MNT="/mnt/nvme_test"
OUT="${DATA_DIR:-.}/nvme_stageA_core.txt"
ROOT="${ASYNCCOMMIT_DIR:-$(pwd)}"

: > "$OUT"
echo "=== STAGE A: REAL LOCAL NVME CORE MATRIX ===" | tee -a "$OUT"
uname -a | tee -a "$OUT"
lscpu | grep -E "Model name|CPU\(s\)|Thread|Core|Socket" | tee -a "$OUT"
nvme id-ctrl "$DEV" 2>/dev/null | grep -iE "mn|vwc|oncs" | tee -a "$OUT"
echo "write_cache=$(cat /sys/block/nvme0n1/queue/write_cache)" | tee -a "$OUT"

# Create a 64 GiB partition for instant mkfs
umount "$MNT" 2>/dev/null || true
if [ ! -b "$PART" ]; then
    echo -e "label: gpt\n,64G,L\n" | sfdisk --force "$DEV" >/dev/null 2>&1
    partprobe "$DEV" 2>/dev/null || sleep 1
    sleep 1
fi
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

echo "=== RAW_NVME_FUA_CEILING ===" | tee -a "$OUT"
for C in 1 16 64 256; do
    echo "=== NVME_RAW_FUA conc=${C} ===" | tee -a "$OUT"
    "${ROOT}/bench_uring" -d "$PART" -m raw_fua -c "$C" -t 4 -W 1 -F 0 -o -f | tee -a "$OUT"
done

# 5-trial core matrix (ext4_fc and xfs, ac=0 vs ac=15)
MODES="append_single append_multi falloc_keep_single falloc_unwrit_single overwrite_single overwrite_multi dsync_single dsync_multi group_commit_uring"
for FS in ext4_fc xfs; do
    for MODE in $MODES; do
        for AC in 0 15; do
            for tr in 1 2 3 4 5; do
                mount_fs "$FS"
                echo "$AC" > /sys/kernel/async_commit/mode
                echo 0 > /sys/kernel/async_commit/stats
                EXTRA="-o -f"
                FSIZE=0
                if [[ "$MODE" == dsync_* ]]; then
                    EXTRA="-o -f -D"
                elif [[ "$MODE" == "group_commit_uring" ]]; then
                    FSIZE=3000
                fi
                echo "=== NVME_CORE fs=${FS} mode=${MODE} ac=${AC} conc=64 trial=${tr} ===" | tee -a "$OUT"
                "${ROOT}/bench_uring" -d "$MNT" -m "$MODE" -c 64 -t 3 -W 1 -F "$FSIZE" $EXTRA | tee -a "$OUT"
                cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
            done
        done
    done
done

# Pthreads user-space Group Commit baseline on real NVMe (ext4_fc & xfs)
for FS in ext4_fc xfs; do
    for tr in 1 2 3 4 5; do
        mount_fs "$FS"
        echo 0 > /sys/kernel/async_commit/mode
        echo "=== NVME_PTHREADS_GC fs=${FS} conc=64 trial=${tr} ===" | tee -a "$OUT"
        "${ROOT}/bench_pthreads" -d "$MNT" -m group_commit_single -c 64 -t 3 -W 1 -o -f | tee -a "$OUT"
    done
done

umount "$MNT" 2>/dev/null || true
echo "=== STAGE A COMPLETE ===" | tee -a "$OUT"
