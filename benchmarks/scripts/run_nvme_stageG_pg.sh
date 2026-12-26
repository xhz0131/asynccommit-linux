#!/usr/bin/env bash
set -euo pipefail

DEV="/dev/nvme0n1"
PART0="${DEV}p1"
PART1="${DEV}p2"
MNT0="/mnt/nvme_m0"
MNT1="/mnt/nvme_m1"
OUT="${DATA_DIR:-.}/nvme_stageG_pg_coloc.txt"
ROOT="${ASYNCCOMMIT_DIR:-$(pwd)}"

: > "$OUT"
echo "=== STAGE G (P2): MULTI-TENANT POSTGRESQL 16 + 16-DB ROCKSDB CO-LOCATION ===" | tee -a "$OUT"
mkdir -p "$MNT0" "$MNT1"

PGBIN=$(ls -d /usr/lib/postgresql/*/bin 2>/dev/null | sort -V | tail -n 1)
if [ -z "$PGBIN" ]; then
    echo "PostgreSQL binaries not found, skipping Stage G." | tee -a "$OUT"
    exit 0
fi
echo "Using PostgreSQL bin: $PGBIN" | tee -a "$OUT"

setup_env() {
    su - postgres -c "$PGBIN/pg_ctl -D $MNT1/pgdata -m immediate stop" >/dev/null 2>&1 || true
    umount "$MNT0" 2>/dev/null || true
    umount "$MNT1" 2>/dev/null || true
    mkfs.ext4 -q -F -E nodiscard -b 4096 -O fast_commit "$PART0"
    mkfs.ext4 -q -F -E nodiscard -b 4096 -O fast_commit "$PART1"
    mount "$PART0" "$MNT0"
    mount "$PART1" "$MNT1"
    mkdir -p "$MNT0/rdb" "$MNT1/pgdata"
    chown -R postgres:postgres "$MNT1/pgdata"
    su - postgres -c "$PGBIN/initdb -D $MNT1/pgdata --no-locale --encoding=UTF8" >/dev/null 2>&1
    cat >> "$MNT1/pgdata/postgresql.conf" <<EOF
shared_buffers = 1GB
max_connections = 128
synchronous_commit = on
wal_sync_method = fdatasync
checkpoint_timeout = 15min
max_wal_size = 4GB
EOF
    su - postgres -c "$PGBIN/pg_ctl -D $MNT1/pgdata -l $MNT1/pg.log start" >/dev/null
    su - postgres -c "$PGBIN/createdb pgbench" >/dev/null
    su - postgres -c "$PGBIN/pgbench -i -s 50 pgbench" >/dev/null 2>&1
}

echo 0 > /sys/kernel/async_commit/prealloc_blks
echo 1 > /sys/kernel/async_commit/trim_enable

for AC in 0 15; do
    for tr in 1 2 3; do
        setup_env
        echo "$AC" > /sys/kernel/async_commit/mode
        echo 0 > /sys/kernel/async_commit/stats
        echo "=== G_PG_COLOC fs=ext4_fc wal=uring_dsync ac=${AC} trial=${tr} ===" | tee -a "$OUT"
        # Run 16-DB RocksDB (14s) concurrently with PostgreSQL 16 pgbench (12s, 16 clients)
        "${ROOT}/real_apps/rocksdb_ycsb_uring" -d "$MNT0/rdb" -b uring_dsync -I 16 -c 2 -r 0 -w 16 -t 14 > /tmp/rdb_coloc.out 2>&1 &
        RDB_PID=$!
        sleep 1
        su - postgres -c "$PGBIN/pgbench -c 16 -j 4 -T 12 -r pgbench" 2>&1 | grep -E "tps =|latency average|number of transactions actually processed" | tee -a "$OUT"
        wait "$RDB_PID" || true
        cat /tmp/rdb_coloc.out | tee -a "$OUT"
        su - postgres -c "$PGBIN/pg_ctl -D $MNT1/pgdata -m fast stop" >/dev/null 2>&1 || true
    done
done

umount "$MNT0" 2>/dev/null || true
umount "$MNT1" 2>/dev/null || true
echo "=== STAGE G COMPLETE ===" | tee -a "$OUT"
