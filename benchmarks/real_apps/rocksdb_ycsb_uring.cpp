/*
 * rocksdb_ycsb_uring.cpp - End-to-End Real RocksDB Storage Engine Benchmark with io_uring WAL
 *
 * Links against upstream unmodified librocksdb (`-lrocksdb -luring -lpthread`).
 * Overrides ONLY `.log` (Write-Ahead Log) `FSWritableFile` via RocksDB's official public
 * `FileSystemWrapper` plugin interface to issue aligned O_DIRECT writes + durable commits
 * through `io_uring` (supporting both linked `WRITE -> FDATASYNC` and single-SQE `RWF_DSYNC`),
 * while keeping 100% of RocksDB's internal architecture intact:
 *   - RocksDB's native `WriteThread` Leader/Follower User-Space Group Commit!
 *   - MemTable skiplist insertion, sequence numbers, column families, & background SST flushes
 *   - YCSB-WriteOnly (100% Sync Put) and YCSB-A (50% Point Get + 50% Sync Update)
 *   - Both Single-Instance DB (1 DB, M client threads) and Multi-Tenant Cloud Node
 *     (K independent RocksDB instances sharing per-core io_uring WAL persistence).
 */
#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <rocksdb/db.h>
#include <rocksdb/env.h>
#include <rocksdb/file_system.h>
#include <rocksdb/options.h>
#include <rocksdb/slice.h>
#ifdef HAVE_LZ4
#include <lz4.h>
#endif

using namespace ROCKSDB_NAMESPACE;

struct ProcStatSnap {
    uint64_t user = 0, nice = 0, sys = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
    uint64_t ctxt = 0;
};

static bool read_proc_stat(ProcStatSnap& s) {
    FILE* f = fopen("/proc/stat", "r");
    if (!f) return false;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "cpu ", 4) == 0) {
            sscanf(line + 4, "%lu %lu %lu %lu %lu %lu %lu %lu",
                   &s.user, &s.nice, &s.sys, &s.idle,
                   &s.iowait, &s.irq, &s.softirq, &s.steal);
        } else if (strncmp(line, "ctxt ", 5) == 0) {
            sscanf(line + 5, "%lu", &s.ctxt);
        }
    }
    fclose(f);
    return true;
}

static inline uint32_t fast_crc32c_sw(uint32_t crc, const uint8_t* data, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0x82f63b78U & (uint32_t)(-(int)(crc & 1)));
    }
    return ~crc;
}

struct ComputeArg {
    int tid;
    std::atomic<bool>* start_flag;
    std::atomic<bool>* stop_flag;
    uint64_t bytes_processed = 0;
    uint64_t checksum_acc = 0;
};

static void* compute_worker(void* arg) {
    ComputeArg* c = (ComputeArg*)arg;
    const size_t blk_sz = 64 * 1024;
    std::vector<char> src(blk_sz);
    std::vector<char> dst(blk_sz + 4096);
    /* Semi-compressible realistic log/telemetry payload (~2.2x ratio) */
    for (size_t i = 0; i < blk_sz; i++) {
        src[i] = (char)(((i % 64) < 32) ? ('A' + (i % 16)) : ((i * 131 + c->tid * 17) & 0xff));
    }

    while (!c->start_flag->load(std::memory_order_acquire)) {
        usleep(100);
    }

    uint64_t iter = 0;
    while (!c->stop_flag->load(std::memory_order_relaxed)) {
        /* Mutate 4 bytes per block so compressor/checksum does real work each round */
        src[iter & (blk_sz - 1)] = (char)(iter ^ (iter >> 8));
#ifdef HAVE_LZ4
        int clen = LZ4_compress_default(src.data(), dst.data(), (int)blk_sz, (int)dst.size());
        uint32_t crc = fast_crc32c_sw(0, (const uint8_t*)dst.data(), (size_t)(clen > 0 ? clen : 64));
#else
        uint32_t crc = fast_crc32c_sw(0, (const uint8_t*)src.data(), blk_sz);
#endif
        c->checksum_acc += crc;
        c->bytes_processed += blk_sz;
        iter++;
    }
    return nullptr;
}

static inline uint64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Thread-local io_uring instance so RocksDB WriteThread Leaders submit zero-lock SQEs */
struct ThreadLocalUring {
    struct io_uring ring;
    bool inited = false;

    ThreadLocalUring() {
        struct io_uring_params p;
        memset(&p, 0, sizeof(p));
        if (io_uring_queue_init_params(256, &ring, &p) == 0) {
            inited = true;
        }
    }
    ~ThreadLocalUring() {
        if (inited) io_uring_queue_exit(&ring);
    }
};

static thread_local ThreadLocalUring tls_ring;

/*
 * UringDirectWalFile: 4 KiB block-aligned O_DIRECT RocksDB WAL FSWritableFile.
 * RocksDB's log::Writer appends variable-sized 7-byte header + record fragments into memory
 * and calls Flush() + Sync()/Fsync() once per RocksDB WriteThread Group-Commit batch!
 * On Sync(), we pad the tail of the current 4 KiB sector (RocksDB WAL recovery natively
 * treats zero-padded sector trailers as valid EOF/padding per log_format.h!) and issue
 * O_DIRECT WRITE + FDATASYNC (or single-SQE RWF_DSYNC) via io_uring.
 */
class UringDirectWalFile : public FSWritableFile {
public:
    UringDirectWalFile(const std::string& fname, int fd, bool use_rwf_dsync)
        : fname_(fname), fd_(fd), use_rwf_dsync_(use_rwf_dsync), file_off_(0), buf_pos_(0) {
        buf_cap_ = 256 * 1024;
        if (posix_memalign(&aligned_buf_, 4096, buf_cap_) != 0) {
            aligned_buf_ = nullptr;
        }
    }

    ~UringDirectWalFile() override {
        if (fd_ >= 0) {
            Close(IOOptions(), nullptr);
        }
        free(aligned_buf_);
    }

    IOStatus Append(const Slice& data, const IOOptions& opts, IODebugContext* dbg) override {
        (void)opts;
        (void)dbg;
        const char* src = data.data();
        size_t rem = data.size();
        while (rem > 0) {
            if (buf_pos_ == buf_cap_) {
                IOStatus s = FlushAlignedFullBlocks(false);
                if (!s.ok()) return s;
            }
            size_t copy_n = std::min(rem, buf_cap_ - buf_pos_);
            memcpy((char*)aligned_buf_ + buf_pos_, src, copy_n);
            buf_pos_ += copy_n;
            src += copy_n;
            rem -= copy_n;
        }
        return IOStatus::OK();
    }

    IOStatus Flush(const IOOptions& opts, IODebugContext* dbg) override {
        (void)opts;
        (void)dbg;
        /* Keep partial <4KB tail buffered until full 4KB or Sync() */
        if (buf_pos_ >= 4096) {
            return FlushAlignedFullBlocks(false);
        }
        return IOStatus::OK();
    }

    IOStatus Sync(const IOOptions& opts, IODebugContext* dbg) override {
        (void)opts;
        (void)dbg;
        return FlushAndPersist(true);
    }

    IOStatus Fsync(const IOOptions& opts, IODebugContext* dbg) override {
        (void)opts;
        (void)dbg;
        return FlushAndPersist(false);
    }

    IOStatus Close(const IOOptions& opts, IODebugContext* dbg) override {
        (void)opts;
        (void)dbg;
        if (fd_ >= 0) {
            if (buf_pos_ > 0) {
                FlushAndPersist(true);
            }
            close(fd_);
            fd_ = -1;
        }
        return IOStatus::OK();
    }

    bool IsSyncThreadSafe() const override { return false; }
    uint64_t GetFileSize(const IOOptions&, IODebugContext*) override {
        return file_off_ + buf_pos_;
    }

private:
    IOStatus SubmitUringWrite(size_t write_len, bool do_sync, bool datasync, bool advance_full) {
        if (!tls_ring.inited) {
            return IOStatus::IOError("io_uring not initialized");
        }
        struct io_uring* r = &tls_ring.ring;
        int expected = 0;

        struct io_uring_sqe* sqe_w = io_uring_get_sqe(r);
        io_uring_prep_write(sqe_w, fd_, aligned_buf_, (unsigned)write_len, file_off_);

        if (do_sync && use_rwf_dsync_) {
            sqe_w->rw_flags |= (datasync ? RWF_DSYNC : RWF_SYNC);
            expected = 1;
        } else if (do_sync) {
            sqe_w->flags |= IOSQE_IO_LINK;
            struct io_uring_sqe* sqe_f = io_uring_get_sqe(r);
            io_uring_prep_fsync(sqe_f, fd_, datasync ? IORING_FSYNC_DATASYNC : 0);
            expected = 2;
        } else {
            expected = 1;
        }

        int sub = io_uring_submit(r);
        if (sub < 0) return IOStatus::IOError("io_uring_submit failed");

        int err = 0;
        for (int i = 0; i < expected; i++) {
            struct io_uring_cqe* cqe = nullptr;
            int w = io_uring_wait_cqe(r, &cqe);
            if (w < 0) return IOStatus::IOError("io_uring_wait_cqe failed");
            if (cqe->res < 0 && err == 0) err = cqe->res;
            io_uring_cqe_seen(r, cqe);
        }
        if (err < 0) {
            return IOStatus::IOError(fname_, strerror(-err));
        }
        if (advance_full) {
            file_off_ += write_len;
        }
        return IOStatus::OK();
    }

    IOStatus FlushAlignedFullBlocks(bool do_sync) {
        size_t full_bytes = buf_pos_ & ~((size_t)4095);
        if (full_bytes == 0) return IOStatus::OK();
        IOStatus s = SubmitUringWrite(full_bytes, do_sync, true, true);
        if (!s.ok()) return s;
        size_t tail = buf_pos_ - full_bytes;
        if (tail > 0) {
            memmove(aligned_buf_, (char*)aligned_buf_ + full_bytes, tail);
        }
        buf_pos_ = tail;
        return IOStatus::OK();
    }

    IOStatus FlushAndPersist(bool datasync) {
        if (buf_pos_ == 0) {
            /* Metadata-only sync */
            struct io_uring* r = &tls_ring.ring;
            struct io_uring_sqe* sqe_f = io_uring_get_sqe(r);
            io_uring_prep_fsync(sqe_f, fd_, datasync ? IORING_FSYNC_DATASYNC : 0);
            io_uring_submit(r);
            struct io_uring_cqe* cqe = nullptr;
            io_uring_wait_cqe(r, &cqe);
            int res = cqe->res;
            io_uring_cqe_seen(r, cqe);
            return res < 0 ? IOStatus::IOError(strerror(-res)) : IOStatus::OK();
        }

        /* Zero-pad tail to 4096 boundary; rewrite current partial sector cleanly on next sync */
        size_t aligned_len = (buf_pos_ + 4095) & ~((size_t)4095);
        if (aligned_len > buf_pos_) {
            memset((char*)aligned_buf_ + buf_pos_, 0, aligned_len - buf_pos_);
        }
        size_t full_blocks = buf_pos_ & ~((size_t)4095);
        size_t partial = buf_pos_ - full_blocks;

        IOStatus s = SubmitUringWrite(aligned_len, true, datasync, false);
        if (!s.ok()) return s;

        /* Advance file_off_ by full 4KB blocks; retain partial block in-place for overwrite on next batch! */
        if (full_blocks > 0) {
            file_off_ += full_blocks;
            if (partial > 0) {
                memmove(aligned_buf_, (char*)aligned_buf_ + full_blocks, partial);
            }
            buf_pos_ = partial;
        }
        return IOStatus::OK();
    }

    std::string fname_;
    int fd_;
    bool use_rwf_dsync_;
    uint64_t file_off_;
    void* aligned_buf_;
    size_t buf_cap_;
    size_t buf_pos_;
};

class UringWalFileSystem : public FileSystemWrapper {
public:
    UringWalFileSystem(const std::shared_ptr<FileSystem>& target, bool use_rwf_dsync)
        : FileSystemWrapper(target), use_rwf_dsync_(use_rwf_dsync) {}

    const char* Name() const override { return "UringWalFileSystem"; }

    IOStatus NewWritableFile(const std::string& fname, const FileOptions& file_opts,
                             std::unique_ptr<FSWritableFile>* result,
                             IODebugContext* dbg) override {
        /* Intercept RocksDB Write-Ahead Log (.log) files for O_DIRECT + io_uring durability */
        if (fname.size() > 4 && fname.substr(fname.size() - 4) == ".log") {
            int fd = open(fname.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0644);
            if (fd >= 0) {
                result->reset(new UringDirectWalFile(fname, fd, use_rwf_dsync_));
                return IOStatus::OK();
            }
        }
        return target()->NewWritableFile(fname, file_opts, result, dbg);
    }

private:
    bool use_rwf_dsync_;
};

struct WorkerArg {
    int tid;
    DB* db;
    int run_sec;
    int read_pct; /* 0 = YCSB Write-Only Sync, 50 = YCSB-A 50R/50U Sync */
    size_t val_size;
    uint64_t key_space;
    std::atomic<bool>* start_flag;
    std::atomic<bool>* stop_flag;
    uint64_t puts_done = 0;
    uint64_t gets_done = 0;
    uint64_t errors = 0;
    std::vector<uint64_t> put_lats_ns;
    std::vector<uint64_t> get_lats_ns;
};

static void* ycsb_worker(void* arg) {
    WorkerArg* w = (WorkerArg*)arg;
    w->put_lats_ns.reserve(250000);
    if (w->read_pct > 0) w->get_lats_ns.reserve(250000);
    std::string val(w->val_size, 'V');
    WriteOptions wopt;
    wopt.sync = true; /* Strict durable WAL commit per transaction */
    ReadOptions ropt;

    uint64_t rng = 0x9e3779b97f4a7c15ULL ^ ((uint64_t)(w->tid + 1) * 0xbf58476d1ce4e5b9ULL);
    auto next_rand = [&]() -> uint64_t {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return rng;
    };

    while (!w->start_flag->load(std::memory_order_acquire)) {
        usleep(100);
    }

    char keybuf[32];
    uint64_t ks = w->key_space > 0 ? w->key_space : 100000ULL;
    while (!w->stop_flag->load(std::memory_order_relaxed)) {
        bool do_read = (w->read_pct > 0) && ((int)(next_rand() % 100) < w->read_pct);
        uint64_t k = next_rand() % ks;
        int klen = snprintf(keybuf, sizeof(keybuf), "user%012llu", (unsigned long long)k);

        if (do_read) {
            std::string out;
            uint64_t t0 = now_ns();
            Status s = w->db->Get(ropt, Slice(keybuf, (size_t)klen), &out);
            uint64_t dt = now_ns() - t0;
            if (s.ok() || s.IsNotFound()) {
                w->gets_done++;
                if (w->get_lats_ns.size() < 250000) w->get_lats_ns.push_back(dt);
            } else {
                w->errors++;
            }
        } else {
            uint64_t t0 = now_ns();
            Status s = w->db->Put(wopt, Slice(keybuf, (size_t)klen), val);
            uint64_t dt = now_ns() - t0;
            if (s.ok()) {
                w->puts_done++;
                if (w->put_lats_ns.size() < 250000) w->put_lats_ns.push_back(dt);
            } else {
                w->errors++;
            }
        }
    }
    return nullptr;
}

int main(int argc, char** argv) {
    std::string base_dir = "/mnt/test/rocksdb_bench";
    std::string backend = "uring_link"; /* posix | uring_link | uring_dsync */
    int num_dbs = 1;
    int threads_per_db = 16;
    int run_sec = 5;
    int read_pct = 0; /* 0 = Sync Fill/Update, 50 = YCSB-A */
    size_t val_size = 1024;
    int preload_keys = 10000;
    int write_buf_mb = 64;
    int compute_threads = 0;

    int opt;
    while ((opt = getopt(argc, argv, "d:b:I:c:t:r:v:K:w:C:")) != -1) {
        switch (opt) {
        case 'd': base_dir = optarg; break;
        case 'b': backend = optarg; break;
        case 'I': num_dbs = atoi(optarg); break;
        case 'c': threads_per_db = atoi(optarg); break;
        case 't': run_sec = atoi(optarg); break;
        case 'r': read_pct = atoi(optarg); break;
        case 'v': val_size = (size_t)atoi(optarg); break;
        case 'K': preload_keys = atoi(optarg); break;
        case 'w': write_buf_mb = atoi(optarg); break;
        case 'C': compute_threads = atoi(optarg); break;
        default:
            fprintf(stderr, "Usage: %s -d <dir> -b <posix|uring_link|uring_dsync> [-I num_dbs] [-c thr_per_db] [-t sec] [-r read_pct] [-v val_bytes] [-K preload_keys] [-w write_buf_mb] [-C compute_threads]\n", argv[0]);
            return 1;
        }
    }

    std::unique_ptr<Env> custom_env;
    std::shared_ptr<FileSystem> ufs;
    if (backend == "uring_link" || backend == "uring_dsync") {
        ufs = std::make_shared<UringWalFileSystem>(FileSystem::Default(), backend == "uring_dsync");
        custom_env = NewCompositeEnv(ufs);
    }

    std::vector<DB*> dbs((size_t)num_dbs, nullptr);
    for (int i = 0; i < num_dbs; i++) {
        char dbpath[512];
        snprintf(dbpath, sizeof(dbpath), "%s/db_%03d", base_dir.c_str(), i);
        Options options;
        options.create_if_missing = true;
        options.write_buffer_size = (size_t)write_buf_mb * 1024ULL * 1024ULL;
        options.max_background_jobs = 2;
        options.compression = kNoCompression;
        if (custom_env) options.env = custom_env.get();

        DestroyDB(dbpath, options);
        Status s = DB::Open(options, dbpath, &dbs[(size_t)i]);
        if (!s.ok()) {
            fprintf(stderr, "RocksDB Open(%s) failed: %s\n", dbpath, s.ToString().c_str());
            return 1;
        }

        /* Preload keys when running mixed read/write workloads (in 5,000-key batches) */
        if (read_pct > 0 && preload_keys > 0) {
            std::string init_v(val_size, 'I');
            char kbuf[32];
            WriteOptions wo;
            wo.sync = false;
            for (int base = 0; base < preload_keys; base += 5000) {
                WriteBatch wb;
                int end = std::min(preload_keys, base + 5000);
                for (int k = base; k < end; k++) {
                    int kl = snprintf(kbuf, sizeof(kbuf), "user%012d", k);
                    wb.Put(Slice(kbuf, (size_t)kl), init_v);
                }
                dbs[(size_t)i]->Write(wo, &wb);
            }
            dbs[(size_t)i]->Flush(FlushOptions());
        }
    }

    int total_threads = num_dbs * threads_per_db;
    std::vector<WorkerArg> args((size_t)total_threads);
    std::vector<pthread_t> tids((size_t)total_threads);
    std::vector<ComputeArg> cargs((size_t)compute_threads);
    std::vector<pthread_t> ctids((size_t)compute_threads);
    std::atomic<bool> start_flag{false};
    std::atomic<bool> stop_flag{false};

    for (int i = 0; i < total_threads; i++) {
        args[(size_t)i].tid = i;
        args[(size_t)i].db = dbs[(size_t)(i / threads_per_db)];
        args[(size_t)i].run_sec = run_sec;
        args[(size_t)i].read_pct = read_pct;
        args[(size_t)i].val_size = val_size;
        args[(size_t)i].key_space = (read_pct > 0 && preload_keys > 0) ? (uint64_t)preload_keys : 100000ULL;
        args[(size_t)i].start_flag = &start_flag;
        args[(size_t)i].stop_flag = &stop_flag;
        pthread_create(&tids[(size_t)i], nullptr, ycsb_worker, &args[(size_t)i]);
    }
    for (int i = 0; i < compute_threads; i++) {
        cargs[(size_t)i].tid = i;
        cargs[(size_t)i].start_flag = &start_flag;
        cargs[(size_t)i].stop_flag = &stop_flag;
        pthread_create(&ctids[(size_t)i], nullptr, compute_worker, &cargs[(size_t)i]);
    }

    ProcStatSnap ps0, ps1;
    struct rusage ru0, ru1;
    read_proc_stat(ps0);
    getrusage(RUSAGE_SELF, &ru0);
    uint64_t t0 = now_ns();
    start_flag.store(true, std::memory_order_release);
    sleep((unsigned)run_sec);
    stop_flag.store(true, std::memory_order_release);

    for (int i = 0; i < total_threads; i++) {
        pthread_join(tids[(size_t)i], nullptr);
    }
    for (int i = 0; i < compute_threads; i++) {
        pthread_join(ctids[(size_t)i], nullptr);
    }
    uint64_t t1 = now_ns();
    getrusage(RUSAGE_SELF, &ru1);
    read_proc_stat(ps1);

    uint64_t puts = 0, gets = 0, errs = 0;
    std::vector<uint64_t> all_lats, all_get_lats;
    for (int i = 0; i < total_threads; i++) {
        puts += args[(size_t)i].puts_done;
        gets += args[(size_t)i].gets_done;
        errs += args[(size_t)i].errors;
        all_lats.insert(all_lats.end(), args[(size_t)i].put_lats_ns.begin(), args[(size_t)i].put_lats_ns.end());
        all_get_lats.insert(all_get_lats.end(), args[(size_t)i].get_lats_ns.begin(), args[(size_t)i].get_lats_ns.end());
    }
    std::sort(all_lats.begin(), all_lats.end());
    std::sort(all_get_lats.begin(), all_get_lats.end());

    uint64_t comp_bytes = 0;
    for (int i = 0; i < compute_threads; i++) comp_bytes += cargs[(size_t)i].bytes_processed;

    double el_s = (double)(t1 - t0) / 1e9;
    double cpu_us = (double)(ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) * 1e6 +
                    (double)(ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec) +
                    (double)(ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec) * 1e6 +
                    (double)(ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec);

    uint64_t d_busy = (ps1.user - ps0.user) + (ps1.nice - ps0.nice) + (ps1.sys - ps0.sys) +
                      (ps1.irq - ps0.irq) + (ps1.softirq - ps0.softirq);
    uint64_t d_all = d_busy + (ps1.idle - ps0.idle) + (ps1.iowait - ps0.iowait) + (ps1.steal - ps0.steal);
    double sys_cpu_pct = d_all > 0 ? (100.0 * (double)d_busy / (double)d_all) : 0.0;
    double ctxt_s = el_s > 0 ? (double)(ps1.ctxt - ps0.ctxt) / el_s : 0.0;
    double comp_mib_s = el_s > 0 ? ((double)comp_bytes / (1024.0 * 1024.0)) / el_s : 0.0;

    auto pct_us = [](const std::vector<uint64_t>& v, double p) -> double {
        if (v.empty()) return 0.0;
        size_t idx = (size_t)((p / 100.0) * (double)(v.size() - 1));
        return (double)v[idx] / 1000.0;
    };

    printf("ROCKSDB_RESULT backend=%s dbs=%d thr_per_db=%d read_pct=%d val_b=%zu comp_thr=%d elapsed_s=%.3f sync_puts=%llu put_ops=%.1f get_ops=%.1f total_ops=%.1f p50_us=%.1f p99_us=%.1f p999_us=%.1f p9999_us=%.1f get_p50_us=%.1f get_p99_us=%.1f get_p999_us=%.1f cpu_us_op=%.2f sys_cpu_pct=%.1f ctxt_s=%.0f comp_mib_s=%.1f errs=%llu\n",
           backend.c_str(), num_dbs, threads_per_db, read_pct, val_size, compute_threads, el_s,
           (unsigned long long)puts,
           el_s > 0 ? (double)puts / el_s : 0.0,
           el_s > 0 ? (double)gets / el_s : 0.0,
           el_s > 0 ? (double)(puts + gets) / el_s : 0.0,
           pct_us(all_lats, 50.0), pct_us(all_lats, 99.0), pct_us(all_lats, 99.9), pct_us(all_lats, 99.99),
           pct_us(all_get_lats, 50.0), pct_us(all_get_lats, 99.0), pct_us(all_get_lats, 99.9),
           (puts + gets) ? cpu_us / (double)(puts + gets) : 0.0,
           sys_cpu_pct, ctxt_s, comp_mib_s,
           (unsigned long long)errs);

    for (int i = 0; i < num_dbs; i++) delete dbs[(size_t)i];
    return errs == 0 ? 0 : 1;
}
