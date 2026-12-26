#!/usr/bin/env bash
set -euo pipefail

DEV="/dev/nvme0n1"
OUT="${DATA_DIR:-.}/nvme_stageD_ablation_multimount.txt"
ROOT="${ASYNCCOMMIT_DIR:-$(pwd)}"

: > "$OUT"
echo "=== STAGE D: STEPWISE ABLATION + MULTI-MOUNT SCALING ===" | tee -a "$OUT"
uname -a | tee -a "$OUT"
lscpu | grep -E "Model name|CPU\(s\)|Thread|Core|Socket" | tee -a "$OUT"
nvme id-ctrl "$DEV" 2>/dev/null | grep -iE "mn|vwc|oncs" | tee -a "$OUT"
echo "write_cache=$(cat /sys/block/nvme0n1/queue/write_cache)" | tee -a "$OUT"

# Ensure 8x64 GiB GPT partitions exist on /dev/nvme0n1
for i in 0 1 2 3 4 5 6 7; do
    umount "/mnt/nvme_m${i}" 2>/dev/null || true
    mkdir -p "/mnt/nvme_m${i}"
done
umount /mnt/nvme_test 2>/dev/null || true

if [ ! -b "${DEV}p8" ]; then
    printf "label: gpt\n,64G,L\n,64G,L\n,64G,L\n,64G,L\n,64G,L\n,64G,L\n,64G,L\n,64G,L\n" | sfdisk --force "$DEV" >/dev/null 2>&1
    partprobe "$DEV" 2>/dev/null || sleep 2
    sleep 2
fi

mount_n() {
    local fs="$1"
    local n="$2"
    for i in $(seq 0 $((n - 1))); do
        local part="${DEV}p$((i + 1))"
        local mnt="/mnt/nvme_m${i}"
        umount "$mnt" 2>/dev/null || true
        if [ "$fs" = "ext4_fc" ]; then
            mkfs.ext4 -q -F -E nodiscard -b 4096 -O fast_commit "$part"
        else
            mkfs.xfs -q -f -K "$part"
        fi
        mount "$part" "$mnt"
    done
}

umount_all() {
    for i in 0 1 2 3 4 5 6 7; do
        umount "/mnt/nvme_m${i}" 2>/dev/null || true
    done
}

# Reset sysfs defaults
echo 0 > /sys/kernel/async_commit/prealloc_blks
echo 1 > /sys/kernel/async_commit/trim_enable

echo "=== PART D1: STEPWISE ABLATION (ext4_fc: 0,1,3,7; xfs: 0,15) ===" | tee -a "$OUT"
for MODE in append_single dsync_single; do
    for AC in 0 1 3 7; do
        for tr in 1 2 3 4 5; do
            mount_n "ext4_fc" 1
            echo "$AC" > /sys/kernel/async_commit/mode
            echo 0 > /sys/kernel/async_commit/stats
            EXTRA="-o -f"
            [ "$MODE" = "dsync_single" ] && EXTRA="-o -f -D"
            echo "=== D1_ABLATION fs=ext4_fc mode=${MODE} ac=${AC} conc=64 trial=${tr} ===" | tee -a "$OUT"
            "${ROOT}/bench_uring" -d /mnt/nvme_m0 -m "$MODE" -c 64 -t 3 -W 1 -F 0 $EXTRA | tee -a "$OUT"
            cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
        done
    done
done

# Long 8s append_multi C=128 to cross dozens of JBD2 rollover epochs (M3 tail-latency ablation)
for AC in 0 1 3 7; do
    for tr in 1 2 3; do
        mount_n "ext4_fc" 1
        echo "$AC" > /sys/kernel/async_commit/mode
        echo 0 > /sys/kernel/async_commit/stats
        TS_ARG=""
        [ "$tr" -eq 1 ] && TS_ARG="-T ${ROOT}/ts_nvme_m3_ac${AC}.csv"
        echo "=== D1_ROLLOVER fs=ext4_fc mode=append_multi ac=${AC} conc=128 dur=8s trial=${tr} ===" | tee -a "$OUT"
        "${ROOT}/bench_uring" -d /mnt/nvme_m0 -m append_multi -c 128 -t 8 -W 1 -F 0 -o -f $TS_ARG | tee -a "$OUT"
        cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
    done
done

# XFS ablation (0 vs 15)
for MODE in append_single dsync_single; do
    for AC in 0 15; do
        for tr in 1 2 3 4 5; do
            mount_n "xfs" 1
            echo "$AC" > /sys/kernel/async_commit/mode
            echo 0 > /sys/kernel/async_commit/stats
            EXTRA="-o -f"
            [ "$MODE" = "dsync_single" ] && EXTRA="-o -f -D"
            echo "=== D1_ABLATION fs=xfs mode=${MODE} ac=${AC} conc=64 trial=${tr} ===" | tee -a "$OUT"
            "${ROOT}/bench_uring" -d /mnt/nvme_m0 -m "$MODE" -c 64 -t 3 -W 1 -F 0 $EXTRA | tee -a "$OUT"
            cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
        done
    done
done

echo "=== PART D2: MULTI-MOUNT SCALING (16 CORES, M=1,2,4,8 MOUNTS) ===" | tee -a "$OUT"
for M in 1 2 4 8; do
    for FS in ext4_fc xfs; do
        for MODE in append_multi dsync_multi; do
            [ "$FS" = "xfs" ] && [ "$MODE" = "dsync_multi" ] && continue
            for AC in 0 15; do
                for tr in 1 2 3; do
                    umount_all
                    mount_n "$FS" "$M"
                    echo "$AC" > /sys/kernel/async_commit/mode
                    echo 0 > /sys/kernel/async_commit/stats
                    EXTRA="-o -f"
                    [ "$MODE" = "dsync_multi" ] && EXTRA="-o -f -D"
                    echo "=== D2_MULTIMOUNT mounts=${M} jobs=16 fs=${FS} mode=${MODE} ac=${AC} conc=64 trial=${tr} ===" | tee -a "$OUT"
                    "${ROOT}/bench_uring" -d /mnt/nvme_m -M "$M" -j 16 -m "$MODE" -c 64 -t 3 -W 1 -F 0 $EXTRA | tee -a "$OUT"
                    cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
                done
            done
        done
    done
done

umount_all
echo "=== STAGE D COMPLETE ===" | tee -a "$OUT"
