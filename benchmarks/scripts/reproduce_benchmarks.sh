#!/usr/bin/env bash
# reproduce_benchmarks.sh - Steady-state preconditioned evaluation & crash-verification suite
# for Unified AsyncCommit Linux 7.3.9 NVMe host.
# Includes:
#   - SSD steady-state preconditioning (sequential fill + 4 KiB random FUA warmup)
#   - E1: 60s steady-state mechanism ablation (5 trials each) to compress trial std < 3%
#   - E2: 60s 16-core single-mount vs multi-mount scaling with adaptive waiter backpressure
#   - E3: dm-flakey mid-flight -EIO propagation + 1,500-slice dm-log-writes crash replay
#         (with automatic debugfs forensic dump on any e2fsck anomaly)
#   - E4: RocksDB 8.9.1 efficiency & LZ4 compute saturation co-location sweep (60s runs)
#   - E5: 300s steady-state endurance & leak check
set -euo pipefail

DEV="${DEV:-/dev/nvme0n1}"
DEV_PART="${DEV_PART:-${DEV}p1}"
MNT="${MNT:-/mnt/nvme_p1}"
RUN_CRASH="${RUN_CRASH:-1}"
PRECOND="${PRECOND:-1}"
STEADY_SEC="${STEADY_SEC:-60}"
ENDURE_SEC="${ENDURE_SEC:-300}"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
if [ -d "${SCRIPT_DIR}/../benchmarks" ]; then
    BENCH_DIR="$(cd "${SCRIPT_DIR}/../benchmarks" && pwd)"
    TESTS_DIR="$(cd "${SCRIPT_DIR}/../tests_and_parsers" && pwd)"
    APPS_DIR="$(cd "${SCRIPT_DIR}/../real_apps" && pwd)"
else
    BENCH_DIR="$SCRIPT_DIR"
    TESTS_DIR="$SCRIPT_DIR"
    APPS_DIR="${SCRIPT_DIR}/real_apps"
fi

BENCH_URING="${BENCH_DIR}/bench_uring"
ROCKSDB_BIN="${APPS_DIR}/rocksdb_ycsb_uring"
OUT="${SCRIPT_DIR}/supplemental_benchmark_results.txt"

mkdir -p "$MNT"
: > "$OUT"
echo "=== ASYNCCOMMIT STEADY-STATE & FAULT-INJECTION SUITE (E1-E5) ===" | tee -a "$OUT"
uname -a | tee -a "$OUT"

if [ "$PRECOND" = "1" ]; then
    echo "=== [PRECONDITIONING] Steady-state NVMe preconditioning on ${DEV_PART} ===" | tee -a "$OUT"
    umount "$MNT" 2>/dev/null || true
    if command -v fio >/dev/null 2>&1; then
        fio --name=seq_fill --filename="$DEV_PART" --rw=write --bs=128k --direct=1 \
            --ioengine=io_uring --iodepth=32 --size=32G --minimal >> "$OUT" 2>&1 || true
        fio --name=rand_fua_steady --filename="$DEV_PART" --rw=randwrite --bs=4k --direct=1 \
            --fdatasync=1 --ioengine=io_uring --iodepth=64 --runtime=120 --time_based \
            --size=32G --minimal >> "$OUT" 2>&1 || true
    else
        "$BENCH_URING" -d "$DEV_PART" -m raw_fua -c 64 -t 120 -W 5 -o -D | tee -a "$OUT"
    fi
fi

remount_ext4() {
    umount "$MNT" 2>/dev/null || true
    mkfs.ext4 -q -F -E nodiscard -b 4096 -O fast_commit "$DEV_PART"
    mount "$DEV_PART" "$MNT"
}

# ==============================================================================
# E1: STEADY-STATE MECHANISM ABLATION (Vanilla, M1, M2(pb=1), M2, M1+M2, Full M1-M3)
# ==============================================================================
echo "=== E1: STEADY-STATE MECHANISM ABLATION (${STEADY_SEC}s x 5 trials) ===" | tee -a "$OUT"
for MODE in append_single dsync_single; do
    EXTRA="-o -f -F 0"
    [ "$MODE" = "dsync_single" ] && EXTRA="-o -f -D -F 0"
    for CFG in "0:0:vanilla" "1:0:m1_only" "2:1:m2_shared_noprealloc" "2:0:m2_adaptive" "3:1:m1_m2_noprealloc" "3:0:m1_m2_adaptive" "7:0:full_m1_m2_m3"; do
        IFS=: read -r AC PB LBL <<< "$CFG"
        for tr in 1 2 3 4 5; do
            remount_ext4
            echo "$AC" > /sys/kernel/async_commit/mode
            [ -f /sys/kernel/async_commit/prealloc_blks ] && echo "$PB" > /sys/kernel/async_commit/prealloc_blks
            [ -f /sys/kernel/async_commit/trim_enable ] && echo 1 > /sys/kernel/async_commit/trim_enable
            echo 0 > /sys/kernel/async_commit/stats
            echo "=== E1_ABL mode=${MODE} cfg=${LBL} ac=${AC} pb=${PB} trial=${tr} ===" | tee -a "$OUT"
            "$BENCH_URING" -d "$MNT" -m "$MODE" -c 64 -t "$STEADY_SEC" -W 5 $EXTRA | tee -a "$OUT"
            cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
        done
    done
done

# ==============================================================================
# E2: 16-CORE SINGLE-MOUNT ADAPTIVE BACKPRESSURE & WHOLE-SYSTEM CPU EFFICIENCY
# ==============================================================================
echo "=== E2: 16-CORE SINGLE-MOUNT BACKPRESSURE SWEEP (${STEADY_SEC}s x 5 trials) ===" | tee -a "$OUT"
[ -f /sys/kernel/async_commit/prealloc_blks ] && echo 0 > /sys/kernel/async_commit/prealloc_blks
for MW in 64 128 256 65536; do
    [ -f /sys/kernel/async_commit/max_waiters ] && echo "$MW" > /sys/kernel/async_commit/max_waiters
    for AC in 0 7; do
        [ "$AC" = "0" ] && [ "$MW" != "128" ] && continue
        for tr in 1 2 3 4 5; do
            remount_ext4
            echo "$AC" > /sys/kernel/async_commit/mode
            echo "=== E2_16CORE ac=${AC} max_waiters=${MW} trial=${tr} ===" | tee -a "$OUT"
            "$BENCH_URING" -d "$MNT" -j 16 -m dsync_multi -c 64 -t "$STEADY_SEC" -W 5 -F 0 -o -f -D | tee -a "$OUT"
        done
    done
done
[ -f /sys/kernel/async_commit/max_waiters ] && echo 128 > /sys/kernel/async_commit/max_waiters

# ==============================================================================
# E3: CRASH CONSISTENCY & MID-FLIGHT DM-FLAKEY -EIO PROPAGATION
# ==============================================================================
echo "=== E3: CRASH CONSISTENCY & FAULT INJECTION ===" | tee -a "$OUT"
BENCH_URING="$BENCH_URING" python3 "${TESTS_DIR}/test_eio_propagation.py" | tee -a "$OUT"
if [ "$RUN_CRASH" = "1" ]; then
    python3 "${TESTS_DIR}/run_crash_1000.py" --bench "$BENCH_URING" --suite mixed_meta --mode 0 | tee -a "$OUT" || true
    python3 "${TESTS_DIR}/run_crash_1000.py" --bench "$BENCH_URING" --suite all | tee -a "$OUT"
fi

# ==============================================================================
# E4 & E5: ROCKSDB EFFICIENCY / CO-LOCATION (60s) + 300s ENDURANCE RUN
# ==============================================================================
echo "=== E4: ROCKSDB EFFICIENCY & COMPUTE CO-LOCATION (${STEADY_SEC}s) ===" | tee -a "$OUT"
for CTHR in 0 8 16; do
    for WAL in uring_dsync uring_link; do
        for AC in 0 15; do
            for tr in 1 2 3; do
                remount_ext4
                echo "$AC" > /sys/kernel/async_commit/mode
                echo "=== E4_CONTENTION comp_thr=${CTHR} wal=${WAL} ac=${AC} trial=${tr} ===" | tee -a "$OUT"
                "$ROCKSDB_BIN" --dir "$MNT" --dbs 16 --threads 2 --wal "$WAL" --comp_threads "$CTHR" --duration "$STEADY_SEC" | tee -a "$OUT"
            done
        done
    done
done

echo "=== E5: ${ENDURE_SEC}s STEADY-STATE ENDURANCE & LEAK CHECK ===" | tee -a "$OUT"
remount_ext4
echo 15 > /sys/kernel/async_commit/mode
grep -E "MemAvailable|Slab|SUnreclaim" /proc/meminfo | tee -a "$OUT"
"$BENCH_URING" -d "$MNT" -m dsync_single -c 32 -t "$ENDURE_SEC" -W 10 -F 0 -o -f -D | tee -a "$OUT"
grep -E "MemAvailable|Slab|SUnreclaim" /proc/meminfo | tee -a "$OUT"
echo "=== ASYNCCOMMIT SUPPLEMENTAL SUITE COMPLETE ===" | tee -a "$OUT"
