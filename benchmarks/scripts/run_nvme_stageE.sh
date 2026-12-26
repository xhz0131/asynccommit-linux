#!/usr/bin/env bash
set -euo pipefail

DEV="/dev/nvme0n1"
PART="${DEV}p1"
MNT="/mnt/nvme_m0"
OUT="${DATA_DIR:-.}/nvme_stageE_sensitivity.txt"
ROOT="${ASYNCCOMMIT_DIR:-$(pwd)}"

: > "$OUT"
echo "=== STAGE E: BLOCK SIZE, QUEUE DEPTH PARETO, & PREALLOC TRADEOFF ===" | tee -a "$OUT"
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

echo 0 > /sys/kernel/async_commit/prealloc_blks
echo 1 > /sys/kernel/async_commit/trim_enable

echo "=== PART E1: BLOCK SIZE SWEEP (4K -> 128K) ===" | tee -a "$OUT"
for BS in 4096 8192 16384 32768 65536 131072; do
    for CFG in "ext4_fc dsync_single" "ext4_fc append_multi" "xfs append_multi"; do
        read -r FS MODE <<< "$CFG"
        for AC in 0 15; do
            for tr in 1 2 3; do
                mount_fs "$FS"
                echo "$AC" > /sys/kernel/async_commit/mode
                echo 0 > /sys/kernel/async_commit/stats
                EXTRA="-o -f"
                [ "$MODE" = "dsync_single" ] && EXTRA="-o -f -D"
                echo "=== E1_BS fs=${FS} mode=${MODE} bs=${BS} ac=${AC} conc=64 trial=${tr} ===" | tee -a "$OUT"
                "${ROOT}/bench_uring" -d "$MNT" -m "$MODE" -b "$BS" -c 64 -t 3 -W 1 -F 0 $EXTRA | tee -a "$OUT"
            done
        done
    done
done

echo "=== PART E2: QUEUE DEPTH PARETO SWEEP (C=1 -> 512) ===" | tee -a "$OUT"
for C in 1 4 16 32 64 128 256 512; do
    for MODE in dsync_single append_single; do
        for AC in 0 15; do
            for tr in 1 2 3; do
                mount_fs "ext4_fc"
                echo "$AC" > /sys/kernel/async_commit/mode
                echo 0 > /sys/kernel/async_commit/stats
                EXTRA="-o -f"
                [ "$MODE" = "dsync_single" ] && EXTRA="-o -f -D"
                echo "=== E2_PARETO fs=ext4_fc mode=${MODE} conc=${C} ac=${AC} trial=${tr} ===" | tee -a "$OUT"
                "${ROOT}/bench_uring" -d "$MNT" -m "$MODE" -c "$C" -t 3 -W 1 -F 0 $EXTRA | tee -a "$OUT"
            done
        done
    done
    if [ "$C" -le 256 ]; then
        for tr in 1 2 3; do
            mount_fs "ext4_fc"
            echo 0 > /sys/kernel/async_commit/mode
            echo "=== E2_PARETO_PTHREADS fs=ext4_fc conc=${C} trial=${tr} ===" | tee -a "$OUT"
            "${ROOT}/bench_pthreads" -d "$MNT" -m group_commit_single -c "$C" -t 3 -W 1 -o -f | tee -a "$OUT"
        done
    fi
done

echo "=== PART E3: ADAPTIVE VS FIXED PREALLOCATION TRADEOFF ===" | tee -a "$OUT"
# Format: label prealloc_blks trim_enable
for CFG in "fixed_1 1 1" "fixed_4 4 1" "fixed_64 64 1" "fixed_512_notrim 512 0" "fixed_512_trim 512 1" "adaptive_trim 0 1"; do
    read -r LABEL PBLKS TRIM <<< "$CFG"
    for tr in 1 2 3; do
        mount_fs "ext4_fc"
        echo 15 > /sys/kernel/async_commit/mode
        echo "$PBLKS" > /sys/kernel/async_commit/prealloc_blks
        echo "$TRIM" > /sys/kernel/async_commit/trim_enable
        echo 0 > /sys/kernel/async_commit/stats
        echo "=== E3_PREALLOC policy=${LABEL} prealloc_blks=${PBLKS} trim=${TRIM} trial=${tr} ===" | tee -a "$OUT"
        "${ROOT}/bench_prealloc_tradeoff" -d "$MNT" -s 2000 -w 16 -t 3 | tee -a "$OUT"
        cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
    done
done

echo 0 > /sys/kernel/async_commit/prealloc_blks
echo 1 > /sys/kernel/async_commit/trim_enable
umount "$MNT" 2>/dev/null || true
echo "=== STAGE E COMPLETE ===" | tee -a "$OUT"
