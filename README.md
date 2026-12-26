# AsyncCommit: A Stackless VFS Durability Architecture for Linux `io_uring`

This repository contains the Linux 7.3.9 kernel patch series, standalone upstream `jbd2`/`ext4` FastCommit crash-recovery bugfix, TLA+ formal specifications, `bpftrace` profiling scripts, microbenchmark and database harnesses, `dm-log-writes` power-loss replay scripts, and aggregated experimental results accompanying the CCPE manuscript:

> **ASYNCCOMMIT: A Stackless VFS Durability Architecture for Linux `io_uring`**  
> *Concurrency and Computation: Practice and Experience (CCPE)*

## Overview

AsyncCommit reconciles non-blocking Linux `io_uring` submission with POSIX filesystem durability and extending direct-I/O appends without user-space API or ABI changes. The kernel implementation (+1,406/-53 LOC across 17 files on Linux 7.3.9) comprises four mechanisms:

- **M1 (VFS & Direct-I/O Durability Continuations):** Non-blocking `f_op->fsync_async` and `iomap` `O_DSYNC`/`RWF_DSYNC` continuation protocol with two-phase epoch coalescing and process-context volatile-cache flush batching.
- **M2 (`ext4` Shared-Lock Extending Direct Appends):** Shared-lock explicit-offset extending direct writes with adaptive 4--512 block unwritten preallocation, close-time space reclamation, and single-handle size-before-convert crash ordering.
- **M3 (Acyclic Journal-Rollover Decoupling):** Three-stage rollover state machine eliminating lock-order inversions between `io_uring` completion paths and `jbd2` full commits.
- **M4 (`XFS` Asynchronous Durability Backend):** Coalesced asynchronous Committed Item List (CIL) log forcing and inline timestamp updates.

## Repository Structure

```text
.
├── patches/
│   ├── asynccommit_linux7_3_9.patch                         # Unified Linux 7.3.9 patch (+1,406/-53 LOC, 17 files)
│   ├── apply_ccpe_ext.py                                    # Optional sysfs ablation knobs (prealloc_blks, trim_enable, max_waiters)
│   └── 0001-jbd2-fix-off-by-one-upper-bound-in-fc_do_one_pass.patch  # Standalone upstream jbd2/ext4 crash-recovery fix (+6/-1 LOC, 2 files)
├── tla/
│   ├── AsyncCommitEpochRollover.tla / .cfg                  # M3 rollover liveness & deadlock-freedom specification
│   ├── CrashAtomicExtend.tla / .cfg                         # M2 single-handle size-before-convert crash-atomicity specification
│   ├── run_tlc.sh                                           # Official TLC model checker runner (auto-downloads tla2tools.jar)
│   ├── run_exhaustive_model_check.py                        # Independent Python exhaustive BFS cross-check
│   ├── tlc_official_results.log                             # Recorded official TLC verification output (63,654 distinct states)
│   └── model_check_results.json                             # Structured exhaustive verification summary
├── benchmarks/
│   ├── bench_uring.c                                        # Core io_uring durable append/overwrite/RWF_DSYNC microbenchmark
│   ├── bench_pthreads.c                                     # Synchronous POSIX pthreads baseline
│   ├── bench_multiraft_wal.c                                # Multi-Raft WAL append workload
│   ├── bench_prealloc_tradeoff.c                            # Preallocation window vs. space/throughput tradeoff benchmark
│   ├── real_apps/
│   │   ├── rocksdb_ycsb_uring.cpp                           # Upstream RocksDB 8.9.1 sector-aligned io_uring WAL FileSystemWrapper
│   │   ├── sqlite_wal_uring.c                               # SQLite WAL durability harness
│   │   └── run_real_databases.sh                            # Database evaluation driver
│   ├── scripts/                                             # Stage A--G NVMe, PostgreSQL 16 colocation, ESSD, and trace runners
│   └── bpftrace/                                            # Kernel io-wq punt and CPU ledger bpftrace scripts (v1--v4)
├── verification/
│   ├── run_crash_1000.py                                    # 1,008-slice dm-log-writes power-loss replay harness
│   ├── run_crash_test.py                                    # FastCommit rollover boundary crash reproducer
│   ├── test_v2_safety_and_space.py                          # Mixed R/W, small-file space reclamation, and -ENOSPC tests
│   ├── test_posix_ext4_regress.py                           # POSIX/ext4 regression suite
│   ├── test_eio_propagation.py                              # dm-flakey EIO propagation verification
│   ├── stress_mixed_isize.c / stress_cancel_kill.c          # Concurrent mixed-size and io_uring cancellation stress tests
│   └── check_jsb.py / test_crash_over310.py / test_mixed_control.py
└── data/
    ├── csv/                                                 # Phase 1 and M3 rollover time-series CSV datasets
    ├── results/                                             # Aggregated NVMe, ESSD, RocksDB, PostgreSQL, crash, and trace logs
    └── scripts/                                             # Result parsers and figure generation script (generate_ccpe_figures.py)
```

## 1. Patching and Building Linux 7.3.9

Obtain the upstream Linux 7.3.9 source tree (`$KERNEL_DIR`), then apply the unified AsyncCommit patch:

```bash
cd "$KERNEL_DIR"
patch -p1 < /path/to/patches/asynccommit_linux7_3_9.patch

# Optional: add runtime sysfs ablation knobs under /sys/kernel/async_commit/
# (prealloc_blks, trim_enable, max_waiters)
python3 /path/to/patches/apply_ccpe_ext.py
```

Ensure `CONFIG_IO_URING=y`, `CONFIG_EXT4_FS=y`, `CONFIG_XFS_FS=y`, `CONFIG_BLK_DEV_DM=y`, and `CONFIG_DM_LOG_WRITES=m` (for crash replay) are enabled in `.config`, then build and install the kernel:

```bash
make -j"$(nproc)"
sudo make modules_install install
```

At runtime, AsyncCommit mechanisms are controlled via `/sys/kernel/async_commit/mode` (bitmask: `0` = vanilla Linux, `1` = M1, `3` = M1+M2, `7` = M1+M2+M3, `15` = M1+M2+M3+M4).

If you only need the standalone upstream `jbd2`/`ext4` FastCommit recovery bugfix on vanilla Linux 7.3.9:

```bash
cd "$KERNEL_DIR"
git am /path/to/patches/0001-jbd2-fix-off-by-one-upper-bound-in-fc_do_one_pass.patch
```

## 2. TLA+ Formal Verification

Requires Java 11+ (`java`) and internet access on the first run to download `tla2tools.jar` (v1.8.0):

```bash
cd tla
bash run_tlc.sh
```

This checks `AsyncCommitEpochRollover.tla` and `CrashAtomicExtend.tla` using their respective `.cfg` files. Recorded official TLC outputs are preserved in `tla/tlc_official_results.log`.

## 3. Benchmarks and Profiling

Build the C/C++ microbenchmarks (requires `liburing-dev`, `gcc`, `g++`, and `bpftrace` for tracing):

```bash
cd benchmarks
gcc -O2 -Wall bench_uring.c -o bench_uring -luring -lpthread
gcc -O2 -Wall bench_pthreads.c -o bench_pthreads -lpthread
gcc -O2 -Wall bench_multiraft_wal.c -o bench_multiraft_wal -luring -lpthread
gcc -O2 -Wall bench_prealloc_tradeoff.c -o bench_prealloc_tradeoff -luring -lpthread
```

To build the RocksDB 8.9.1 `UringDirectWalFile` harness, link against RocksDB 8.9.1 and `liburing`:

```bash
g++ -O2 -std=c++17 real_apps/rocksdb_ycsb_uring.cpp -o real_apps/rocksdb_ycsb_uring \
    -lrocksdb -luring -lpthread -lz -lbz2 -lsnappy -llz4 -lzstd
```

Stage runner scripts in `benchmarks/scripts/` accept `ASYNCCOMMIT_DIR` (directory containing built binaries) and `DATA_DIR` (output directory):

```bash
export ASYNCCOMMIT_DIR="$(pwd)/benchmarks"
export DATA_DIR="$(pwd)/out"
mkdir -p "$DATA_DIR"
sudo -E bash benchmarks/scripts/run_nvme_stageA.sh
```

## 4. Crash-Consistency and Safety Verification

Requires root privileges, `dmsetup`, `replay-log` (`dm-log-writes`), `e2fsck`, and a compiled `bench_uring` binary:

```bash
export ASYNCCOMMIT_DIR="$(pwd)/benchmarks"
export BENCH_URING="$(pwd)/benchmarks/bench_uring"

# Run 1,008 power-loss crash slices across FUA/flush and mid-flight states
sudo -E python3 verification/run_crash_1000.py

# Run mixed R/W, close-time space reclamation, and -ENOSPC safety suite
sudo -E python3 verification/test_v2_safety_and_space.py
```

## License

The Linux kernel patches and accompanying artifact code in this repository are released under the **GNU General Public License v2.0 (GPL-2.0)**, matching the Linux kernel license.

## Citation

If you use this artifact in your research, please cite:

```bibtex
@article{asynccommit_ccpe,
  author = {Huaze Xu and Hanghang Chen},
  title   = {{ASYNCCOMMIT}: A Stackless VFS Durability Architecture for Linux \texttt{io\_uring}},
  journal = {Concurrency and Computation: Practice and Experience},
  year    = {2026},
  note    = {Under review / forthcoming}
}
```
