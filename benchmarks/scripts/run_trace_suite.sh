#!/bin/bash
set -euo pipefail

setup_nullblk() {
    local lat_ns="$1"
    umount /mnt/test 2>/dev/null || true
    rmmod null_blk 2>/dev/null || true
    modprobe null_blk nr_devices=1 gb=4 irqmode=2 completion_nsec="${lat_ns}" memory_backed=1 submit_queues=4 hw_queue_depth=256
    sleep 0.3
}

mount_fs() {
    local fs_type="$1"
    umount /mnt/test 2>/dev/null || true
    mkdir -p /mnt/test
    if [ "$fs_type" = "ext4_default" ]; then
        mkfs.ext4 -q -F -O ^fast_commit /dev/nullb0
        mount /dev/nullb0 /mnt/test
    elif [ "$fs_type" = "ext4_fc" ]; then
        mkfs.ext4 -q -F -O fast_commit /dev/nullb0
        mount /dev/nullb0 /mnt/test
    elif [ "$fs_type" = "xfs" ]; then
        mkfs.xfs -q -f /dev/nullb0
        mount /dev/nullb0 /mnt/test
    fi
}

run_traced() {
    local label="$1"
    local fs="$2"
    local mode="$3"
    local conc="$4"
    local extra="$5"

    echo "============================================================"
    echo "TRACE CASE: $label (fs=$fs mode=$mode conc=$conc extra=$extra)"
    echo "============================================================"
    mount_fs "$fs"

    local maj_dec
    maj_dec=$((16#$(stat -c '%t' /dev/nullb0)))

    # Start bpftrace in background, wait 1.5s for probes to attach, run bench for 3s (1s warmup + 2s meas), stop bpftrace
    timeout -s INT 8 bpftrace ${ASYNCCOMMIT_DIR:-.}/trace_mve_v2.bt "$maj_dec" > /tmp/bt_out.txt 2>&1 &
    BT_PID=$!
    sleep 1.5

    ${ASYNCCOMMIT_DIR:-.}/bench_uring -d /mnt/test -m "$mode" -c "$conc" -t 2 -W 1 $extra

    kill -INT $BT_PID 2>/dev/null || true
    wait $BT_PID 2>/dev/null || true

    if [ -f /proc/fs/ext4/nullb0/fc_info ]; then
        echo "--- FC_INFO ---"
        cat /proc/fs/ext4/nullb0/fc_info
    fi
    echo "--- BPFTRACE ---"
    cat /tmp/bt_out.txt
}

OUT="${ASYNCCOMMIT_DIR:-.}/trace_results.txt"
: > "$OUT"

setup_nullblk 10000
run_traced "ext4_fc_10us_append_multi_c1"    ext4_fc      append_multi    1   ""     | tee -a "$OUT"
run_traced "ext4_fc_10us_append_multi_c64"   ext4_fc      append_multi    64  ""     | tee -a "$OUT"
run_traced "ext4_fc_10us_append_multi_c256"  ext4_fc      append_multi    256 ""     | tee -a "$OUT"
run_traced "ext4_fc_10us_append_single_c64"  ext4_fc      append_single   64  ""     | tee -a "$OUT"
run_traced "ext4_fc_10us_append_single_c256" ext4_fc      append_single   256 ""     | tee -a "$OUT"
run_traced "ext4_fc_10us_overwr_multi_c256"  ext4_fc      overwrite_multi 256 ""     | tee -a "$OUT"
run_traced "ext4_fc_10us_odirect_multi_c256" ext4_fc      append_multi    256 "-o -f" | tee -a "$OUT"
run_traced "ext4_def_10us_append_multi_c256" ext4_default append_multi    256 ""     | tee -a "$OUT"
run_traced "xfs_10us_append_multi_c256"      xfs          append_multi    256 ""     | tee -a "$OUT"

setup_nullblk 30000
run_traced "ext4_fc_30us_append_multi_c256"  ext4_fc      append_multi    256 ""     | tee -a "$OUT"
run_traced "ext4_fc_30us_append_single_c256" ext4_fc      append_single   256 ""     | tee -a "$OUT"
run_traced "xfs_30us_append_multi_c256"      xfs          append_multi    256 ""     | tee -a "$OUT"

echo "============================================================"
echo "CONTROL: iowq_max_workers sweep (ext4_fc 10us C=256)"
echo "============================================================"
setup_nullblk 10000
for W in 4 16 64 128 256; do
    for MODE in append_multi append_single; do
        mount_fs ext4_fc
        echo "=== WORKERS_TEST mode=$MODE conc=256 max_workers=$W ===" | tee -a "$OUT"
        ${ASYNCCOMMIT_DIR:-.}/bench_uring -d /mnt/test -m "$MODE" -c 256 -t 2 -W 1 -w "$W" | tee -a "$OUT"
    done
done

echo "=== TRACE SUITE COMPLETE ==="
