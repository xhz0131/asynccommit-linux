#!/usr/bin/env bash
# run_real_databases.sh - End-to-End Real Open-Source Storage Engines Evaluation
# Evaluates:
#   1. RocksDB (upstream librocksdb + io_uring O_DIRECT WAL: Single-DB Group Commit & 16-DB Multi-Tenant,
#      YCSB Write-Only Sync & YCSB-A 50R/50U Sync, linked WRITE->FSYNC & single-SQE RWF_DSYNC)
#   2. SQLite 3 (upstream libsqlite3 WAL + synchronous=FULL over io_uring VFS: 16 & 64 Multi-Tenant SQL OLTP)
#   3. Optional PostgreSQL (pgbench TPC-B write-intensive transactions when pgbench/postgres installed)
#
# Usage:
#   sudo bash real_apps/run_real_databases.sh <mount_dir> [trials=5] [run_sec=5]
set -euo pipefail

MNT="${1:-/mnt/test}"
TRIALS="${2:-5}"
RUN_SEC="${3:-5}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="${SCRIPT_DIR}/real_db_results.txt"

echo "=== Preparing Real Database Dependencies & Binaries ==="
if ! dpkg -s librocksdb-dev libsqlite3-dev liburing-dev >/dev/null 2>&1; then
    if command -v apt-get >/dev/null 2>&1; then
        apt-get update -qq && apt-get install -y -qq g++ librocksdb-dev libsqlite3-dev liburing-dev
    fi
fi

g++ -O2 -std=c++17 -Wall -Wextra -pthread \
    -o "${SCRIPT_DIR}/rocksdb_ycsb_uring" "${SCRIPT_DIR}/rocksdb_ycsb_uring.cpp" \
    -lrocksdb -luring -lpthread -ldl

gcc -O2 -Wall -Wextra -pthread \
    -o "${SCRIPT_DIR}/sqlite_wal_uring" "${SCRIPT_DIR}/sqlite_wal_uring.c" \
    -lsqlite3 -luring -lpthread -ldl

echo "=== REAL OPEN-SOURCE DATABASE EVALUATION (MNT=${MNT}, TRIALS=${TRIALS}, SEC=${RUN_SEC}) ===" | tee -a "$OUT"

# 1. RocksDB Single-Instance (Native RocksDB WriteThread Group Commit ON!)
for READ_PCT in 0 50; do
    WL_NAME=$([ "$READ_PCT" -eq 0 ] && echo "ycsb_sync_put" || echo "ycsb_a_50r50u")
    # Baseline: stock RocksDB POSIX WAL
    for tr in $(seq 1 "$TRIALS"); do
        rm -rf "${MNT}/rocksdb_bench" && mkdir -p "${MNT}/rocksdb_bench"
        echo 0 > /sys/kernel/async_commit/mode
        echo "=== DB=RocksDB scope=single_db wl=${WL_NAME} backend=posix ac=0 trial=${tr} ===" | tee -a "$OUT"
        "${SCRIPT_DIR}/rocksdb_ycsb_uring" -d "${MNT}/rocksdb_bench" -b posix -I 1 -c 16 -t "$RUN_SEC" -r "$READ_PCT" | tee -a "$OUT"
    done
    # Vanilla io_uring vs AsyncCommit (linked WRITE->FSYNC and single-SQE RWF_DSYNC)
    for BACKEND in uring_link uring_dsync; do
        for AC in 0 15; do
            for tr in $(seq 1 "$TRIALS"); do
                rm -rf "${MNT}/rocksdb_bench" && mkdir -p "${MNT}/rocksdb_bench"
                echo "$AC" > /sys/kernel/async_commit/mode
                echo 0 > /sys/kernel/async_commit/stats
                echo "=== DB=RocksDB scope=single_db wl=${WL_NAME} backend=${BACKEND} ac=${AC} trial=${tr} ===" | tee -a "$OUT"
                "${SCRIPT_DIR}/rocksdb_ycsb_uring" -d "${MNT}/rocksdb_bench" -b "$BACKEND" -I 1 -c 16 -t "$RUN_SEC" -r "$READ_PCT" | tee -a "$OUT"
            done
        done
    done
done

# 2. RocksDB Multi-Tenant Cloud Node (16 independent RocksDB instances x 2 threads = 32 concurrent WALs)
for AC in 0 15; do
    for BACKEND in uring_link uring_dsync; do
        for tr in $(seq 1 "$TRIALS"); do
            rm -rf "${MNT}/rocksdb_bench" && mkdir -p "${MNT}/rocksdb_bench"
            echo "$AC" > /sys/kernel/async_commit/mode
            echo 0 > /sys/kernel/async_commit/stats
            echo "=== DB=RocksDB scope=multitenant_16db wl=ycsb_sync_put backend=${BACKEND} ac=${AC} trial=${tr} ===" | tee -a "$OUT"
            "${SCRIPT_DIR}/rocksdb_ycsb_uring" -d "${MNT}/rocksdb_bench" -b "$BACKEND" -I 16 -c 2 -t "$RUN_SEC" -r 0 | tee -a "$OUT"
        done
    done
done
rm -rf "${MNT}/rocksdb_bench"

# 3. SQLite 3 WAL Relational OLTP (16 & 64 Multi-Tenant SQL Databases)
for TENANTS in 16 64; do
    for tr in $(seq 1 "$TRIALS"); do
        rm -rf "${MNT}/sqlite_bench" && mkdir -p "${MNT}/sqlite_bench"
        echo 0 > /sys/kernel/async_commit/mode
        echo "=== DB=SQLite3_WAL tenants=${TENANTS} vfs=unix ac=0 trial=${tr} ===" | tee -a "$OUT"
        "${SCRIPT_DIR}/sqlite_wal_uring" "${MNT}/sqlite_bench" unix "$TENANTS" "$RUN_SEC" | tee -a "$OUT"
    done
    for AC in 0 15; do
        for tr in $(seq 1 "$TRIALS"); do
            rm -rf "${MNT}/sqlite_bench" && mkdir -p "${MNT}/sqlite_bench"
            echo "$AC" > /sys/kernel/async_commit/mode
            echo 0 > /sys/kernel/async_commit/stats
            echo "=== DB=SQLite3_WAL tenants=${TENANTS} vfs=uring_vfs ac=${AC} trial=${tr} ===" | tee -a "$OUT"
            "${SCRIPT_DIR}/sqlite_wal_uring" "${MNT}/sqlite_bench" uring_vfs "$TENANTS" "$RUN_SEC" | tee -a "$OUT"
        done
    done
done
rm -rf "${MNT}/sqlite_bench"

echo "=== REAL DATABASE EVALUATION COMPLETE: ${OUT} ===" | tee -a "$OUT"
