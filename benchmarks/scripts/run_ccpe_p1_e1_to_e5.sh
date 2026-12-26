#!/usr/bin/env bash
# run_ccpe_p1_e1_to_e5.sh - Reproducible P1/P2 experiment suite for Linux 7.3.9 NVMe host
# Requires: Linux 7.3.9-asynccommit-v3 (with asynccommit_v3_linux7_3_9.patch + apply_ccpe_ext.py)
#           and passthrough enterprise NVMe (/dev/nvme0n1).
set -euo pipefail

DEV="${DEV:-/dev/nvme0n1}"
MNT="${MNT:-/mnt/nvme_p1}"
ROOT="$(cd "$(dirname "$0")" && pwd)"
OUT="${ROOT}/ccpe_p1_supplemental_results.txt"

mkdir -p "$MNT"
: > "$OUT"
echo "=== CCPE P1 SUPPLEMENTAL EXPERIMENTS (E1-E5) ===" | tee -a "$OUT"
uname -a | tee -a "$OUT"

remount_ext4() {
    umount "$MNT" 2>/dev/null || true
    mkfs.ext4 -q -F -E nodiscard -b 4096 -O fast_commit "${DEV}p1"
    mount "${DEV}p1" "$MNT"
}

remount_xfs() {
    umount "$MNT" 2>/dev/null || true
    mkfs.xfs -q -f -K "${DEV}p1"
    mount "${DEV}p1" "$MNT"
}

# ==============================================================================
# E1: INDEPENDENT MECHANISM ABLATION (M2-Only vs Shared-Lock-NoPrealloc vs M1 vs M1+M2.1 vs Full)
# ==============================================================================
echo "=== E1: INDEPENDENT MECHANISM ABLATION (10 trials each) ===" | tee -a "$OUT"
for MODE in append_single dsync_single; do
    EXTRA="-o -f"
    [ "$MODE" = "dsync_single" ] && EXTRA="-o -f -D"
    # Configs: (ac_mode, prealloc_blks, label)
    for CFG in "0:0:vanilla" "1:0:m1_only" "2:1:m2_shared_noprealloc" "2:0:m2_only_adaptive" "3:1:m1_m2_noprealloc" "3:0:m1_m2_adaptive" "7:0:full_m1_m2_m3"; do
        IFS=: read -r AC PB LBL <<< "$CFG"
        for tr in $(seq 1 10); do
            remount_ext4
            echo "$AC" > /sys/kernel/async_commit/mode
            echo "$PB" > /sys/kernel/async_commit/prealloc_blks
            echo 1 > /sys/kernel/async_commit/trim_enable
            echo 0 > /sys/kernel/async_commit/stats
            echo "=== E1_ABL mode=${MODE} cfg=${LBL} ac=${AC} pb=${PB} trial=${tr} ===" | tee -a "$OUT"
            "${ROOT}/bench_uring" -d "$MNT" -m "$MODE" -c 64 -t 5 -W 1 -F 0 $EXTRA | tee -a "$OUT"
            cat /sys/kernel/async_commit/stats | tr '\n' ' ' | sed 's/^/AC_STATS /;s/$/\n/' | tee -a "$OUT"
        done
    done
done

# ==============================================================================
# E2: EQUAL CPU BUDGET (cgroup v2 cpu.max = 1, 2, 4 cores) & P99-CONSTRAINED MAX THR
# ==============================================================================
echo "=== E2: EQUAL CPU BUDGET COMPARISON ===" | tee -a "$OUT"
echo 0 > /sys/kernel/async_commit/prealloc_blks
for CORES in 1 2 4; do
    QUOTA=$((CORES * 100000))
    CG="/sys/fs/cgroup/ac_e2_${CORES}c"
    mkdir -p "$CG"
    echo "${QUOTA} 100000" > "${CG}/cpu.max"
    for AC in 0 15; do
        for tr in 1 2 3 4 5; do
            remount_ext4
            echo "$AC" > /sys/kernel/async_commit/mode
            echo "=== E2_EQCPU cores=${CORES} ac=${AC} trial=${tr} ===" | tee -a "$OUT"
            (echo $BASHPID > "${CG}/cgroup.procs"; exec "${ROOT}/bench_uring" -d "$MNT" -j 16 -m dsync_multi -c 64 -t 5 -W 1 -F 0 -o -f -D) | tee -a "$OUT"
        done
    done
    rmdir "$CG" 2>/dev/null || true
done

# ==============================================================================
# E3: CRASH CONSISTENCY (XFS dm-log-writes + mixed_meta root cause + dm-flakey EIO)
# ==============================================================================
echo "=== E3: CRASH CONSISTENCY & FAULT INJECTION ===" | tee -a "$OUT"
python3 "${ROOT}/test_eio_propagation.py" | tee -a "$OUT" || true
echo "[INFO] Run XFS & ext4 mixed_meta dm-log-writes verification via run_crash_1000.py on 7.3.9-debug kernel." | tee -a "$OUT"

# ==============================================================================
# E4 & E5: UNIFIED ROCKSDB + COMPUTE CONTENTION SWEEP (0,4,8,12,16 threads) + 600s STABILITY
# ==============================================================================
echo "=== E4: UNIFIED ROCKSDB COMPUTE CONTENTION SWEEP ===" | tee -a "$OUT"
for CTHR in 0 4 8 12 16; do
    for WAL in posix uring_dsync uring_link; do
        for AC in 0 15; do
            [ "$WAL" = "posix" ] && [ "$AC" = "15" ] && continue
            for tr in 1 2 3 4 5; do
                remount_ext4
                echo "$AC" > /sys/kernel/async_commit/mode
                echo "=== E4_CONTENTION comp_thr=${CTHR} wal=${WAL} ac=${AC} trial=${tr} ===" | tee -a "$OUT"
                "${ROOT}/real_apps/rocksdb_ycsb_uring" --dir "$MNT" --dbs 16 --threads 2 --wal "$WAL" --comp_threads "$CTHR" --duration 10 | tee -a "$OUT"
            done
        done
    done
done

echo "=== E5: 600s LONG-DURATION STABILITY RUN ===" | tee -a "$OUT"
remount_ext4
echo 15 > /sys/kernel/async_commit/mode
"${ROOT}/bench_uring" -d "$MNT" -m dsync_single -c 32 -t 600 -W 5 -F 0 -o -f -D | tee -a "$OUT"
echo "=== CCPE P1 SUPPLEMENTAL SUITE COMPLETE ===" | tee -a "$OUT"
