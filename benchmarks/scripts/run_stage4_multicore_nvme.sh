#!/usr/bin/env bash
# run_stage4_multicore_nvme.sh - Turnkey Stage 4 Final Harvest for Multi-Core Bare-Metal Server
#
# Designed for 16-32+ physical-core server equipped with two real NVMe SSDs:
#   1. ENT_NVME  (Enterprise PLP NVMe, volatile write cache disabled / WCE=0, e.g., Samsung PM9A3)
#   2. CONS_NVME (Consumer NVMe, volatile write cache enabled / WCE=1, e.g., Samsung 990 Pro)
#
# Usage:
#   sudo ENT_NVME=/dev/nvme1n1 CONS_NVME=/dev/nvme2n1 CORES="1 2 4 8 16 32" \
#        bash run_stage4_multicore_nvme.sh
set -euo pipefail

ENT_NVME="${ENT_NVME:-}"
CONS_NVME="${CONS_NVME:-}"
CORES="${CORES:-1 2 4 8 16 32}"
TRIALS="${TRIALS:-5}"
RUN_SEC="${RUN_SEC:-10}"
ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="${ROOT_DIR}/stage4_baremetal_results"
mkdir -p "$OUT_DIR"
OUT="${OUT_DIR}/stage4_master.log"

if [ -z "$ENT_NVME" ] || [ ! -b "$ENT_NVME" ]; then
    echo "ERROR: Please set ENT_NVME=/dev/nvmeXn1 (dedicated non-root Enterprise NVMe partition/device)" >&2
    exit 1
fi

# Lock CPU frequency governor to performance for low-jitter bare-metal benchmarking
for gov in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    [ -f "$gov" ] && echo performance > "$gov" || true
done
swapoff -a || true

echo "=== Building User-Space Benchmarks ==="
gcc -O2 -Wall -Wextra -pthread -o "${ROOT_DIR}/bench_uring" "${ROOT_DIR}/bench_uring.c" -luring
gcc -O2 -Wall -Wextra -pthread -o "${ROOT_DIR}/bench_pthreads" "${ROOT_DIR}/bench_pthreads.c"
gcc -O2 -Wall -Wextra -pthread -o "${ROOT_DIR}/bench_multiraft_wal" "${ROOT_DIR}/bench_multiraft_wal.c" -luring

echo "=== STAGE 4 BARE-METAL MULTI-CORE + DUAL-NVME HARVEST ===" | tee -a "$OUT"
uname -a | tee -a "$OUT"
lscpu | tee -a "$OUT"

mount_nvme_fs() {
    local dev="$1"
    local fs="$2"
    umount /mnt/nvme_test 2>/dev/null || true
    mkdir -p /mnt/nvme_test
    if [ "$fs" = "ext4_fc" ]; then
        mkfs.ext4 -q -F -b 4096 -O fast_commit "$dev"
        mount "$dev" /mnt/nvme_test
    elif [ "$fs" = "ext4_def" ]; then
        mkfs.ext4 -q -F -b 4096 -O ^fast_commit "$dev"
        mount "$dev" /mnt/nvme_test
    elif [ "$fs" = "xfs" ]; then
        mkfs.xfs -q -f "$dev"
        mount "$dev" /mnt/nvme_test
    fi
}

run_nvme_suite() {
    local tag="$1"
    local dev="$2"
    local bname
    bname="$(basename "$dev" | sed 's/p[0-9]*$//')"
    echo "=== DEVICE: ${tag} (${dev}) write_cache=$(cat /sys/block/${bname}/queue/write_cache 2>/dev/null || echo unknown) ===" | tee -a "$OUT"

    # Raw hardware FUA ceiling on this physical NVMe
    for C in 1 16 64 256; do
        "${ROOT_DIR}/bench_uring" -d "$dev" -m raw_fua -c "$C" -t "$RUN_SEC" -W 2 -F 0 -o -f | tee -a "$OUT"
    done

    # Batch 1: Full Matrix across ext4_fc, ext4_def, XFS + Strong Baselines (5 trials, 10s steady-state)
    for FS in ext4_fc xfs; do
        for AC in 0 15; do
            for MODE in append_single append_multi falloc_keep_single falloc_unwrit_single overwrite_single overwrite_multi dsync_single dsync_multi group_commit_uring; do
                for tr in $(seq 1 "$TRIALS"); do
                    mount_nvme_fs "$dev" "$FS"
                    echo "$AC" > /sys/kernel/async_commit/mode
                    echo 0 > /sys/kernel/async_commit/stats
                    EXTRA="-o -f"
                    [[ "$MODE" == dsync_* ]] && EXTRA="-o -f -D"
                    echo "=== S4_NVME dev_tag=${tag} fs=${FS} ac=${AC} mode=${MODE} conc=64 trial=${tr} ===" | tee -a "$OUT"
                    "${ROOT_DIR}/bench_uring" -d /mnt/nvme_test -m "$MODE" -c 64 -t "$RUN_SEC" -W 2 -F 0 $EXTRA | tee -a "$OUT"
                    cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
                done
            done
        done
    done

    # Batch 2: 1 -> 32 Core Scaling (directly addresses overwrite_multi & multi-core scalability!)
    for JR in $CORES; do
        [ "$JR" -gt "$(nproc)" ] && continue
        for FS in ext4_fc xfs; do
            for AC in 0 15; do
                for MODE in overwrite_multi append_multi append_single dsync_multi; do
                    for tr in $(seq 1 "$TRIALS"); do
                        mount_nvme_fs "$dev" "$FS"
                        echo "$AC" > /sys/kernel/async_commit/mode
                        EXTRA="-o -f"
                        [[ "$MODE" == dsync_* ]] && EXTRA="-o -f -D"
                        echo "=== S4_SCALE dev_tag=${tag} jobs=${JR} fs=${FS} ac=${AC} mode=${MODE} conc=64 trial=${tr} ===" | tee -a "$OUT"
                        "${ROOT_DIR}/bench_uring" -d /mnt/nvme_test -j "$JR" -m "$MODE" -c 64 -t "$RUN_SEC" -W 2 -F 0 $EXTRA | tee -a "$OUT"
                    done
                done
            done
        done
    done

    # Batch 3: Real Open-Source Databases (RocksDB + SQLite3 WAL)
    for FS in ext4_fc xfs; do
        mount_nvme_fs "$dev" "$FS"
        echo "=== S4_REALDB dev_tag=${tag} fs=${FS} ===" | tee -a "$OUT"
        bash "${ROOT_DIR}/real_apps/run_real_databases.sh" /mnt/nvme_test "$TRIALS" "$RUN_SEC" | tee -a "$OUT"
    done
    umount /mnt/nvme_test 2>/dev/null || true
}

run_nvme_suite "enterprise_plp_nvme" "$ENT_NVME"
if [ -n "$CONS_NVME" ] && [ -b "$CONS_NVME" ]; then
    run_nvme_suite "consumer_wce_nvme" "$CONS_NVME"
fi

echo "=== STAGE 4 BARE-METAL HARVEST COMPLETE: ${OUT} ===" | tee -a "$OUT"
