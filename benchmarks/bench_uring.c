#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <stdatomic.h>
#include <liburing.h>

#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif

#define MAX_SAMPLES 3000000
#define MAX_TS_BUCKETS 36000 /* Up to 360s at 10ms resolution */
#define REQ_TYPE_WRITE 1
#define REQ_TYPE_FSYNC 2
#define REQ_TYPE_RAW   3
#define REQ_TYPE_DSYNC 4
#define REQ_TYPE_READ  5
#define REQ_TYPE_NOWAIT_OW 6
#define REQ_TYPE_GC_WRITE  7
#define REQ_TYPE_GC_FSYNC  8

enum bench_mode {
    MODE_APPEND_MULTI = 0,
    MODE_APPEND_SINGLE,
    MODE_OAPPEND_SINGLE,
    MODE_OVERWRITE_MULTI,
    MODE_OVERWRITE_SINGLE,
    MODE_FALLOC_KEEP_SINGLE,     /* fallocate(FALLOC_FL_KEEP_SIZE): etcd-style prealloc */
    MODE_FALLOC_UNWRIT_SINGLE,   /* fallocate(0): unwritten extent prealloc */
    MODE_OVERWRITE_NOFSYNC_SGL,  /* Waterfall rung: pure O_DIRECT overwrite without fsync */
    MODE_GROUP_COMMIT_URING,     /* Strong baseline: event-loop contiguous user-space group commit */
    MODE_DSYNC_MULTI,
    MODE_DSYNC_SINGLE,
    MODE_MIXED_RW,
    MODE_RAW_FUA,
    MODE_RAW_WRITE
};

struct slot_ctx {
    int id;
    int fd;
    int read_fd;
    uint64_t next_off;
    uint64_t read_off;
    uint64_t start_ns;
    uint64_t write_done_ns;
    void *buf;
    bool is_read_slot;
    int batch_count; /* For MODE_GROUP_COMMIT_URING */
};

struct ts_bucket {
    uint32_t ops;
    uint64_t sum_ns;
    uint64_t max_ns;
};

static inline uint64_t pack_ud(uint32_t slot_id, uint32_t type) {
    return ((uint64_t)slot_id << 32) | (uint64_t)type;
}
static inline uint32_t ud_slot(uint64_t ud) { return (uint32_t)(ud >> 32); }
static inline uint32_t ud_type(uint64_t ud) { return (uint32_t)(ud & 0xffffffffu); }

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t xorshift64(uint64_t *state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static inline void record_sample_r(uint64_t *arr, size_t cap, size_t *stored,
                                   uint64_t *seen, uint64_t *rng, uint64_t val) {
    uint64_t k = (*seen)++;
    if (k < cap) {
        arr[k] = val;
        *stored = (size_t)(k + 1);
    } else {
        uint64_t idx = xorshift64(rng) % (k + 1);
        if (idx < cap) {
            arr[idx] = val;
        }
    }
}

struct proc_stat_snap {
    uint64_t user, nice, sys, idle, iowait, irq, softirq, steal;
    uint64_t ctxt;
};

static int read_proc_stat(struct proc_stat_snap *s) {
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return -1;
    memset(s, 0, sizeof(*s));
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "cpu ", 4) == 0) {
            sscanf(line + 4, "%lu %lu %lu %lu %lu %lu %lu %lu",
                   &s->user, &s->nice, &s->sys, &s->idle,
                   &s->iowait, &s->irq, &s->softirq, &s->steal);
        } else if (strncmp(line, "ctxt ", 5) == 0) {
            sscanf(line + 5, "%lu", &s->ctxt);
        }
    }
    fclose(f);
    return 0;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint64_t pct(uint64_t *arr, size_t n, double p) {
    if (n == 0) return 0;
    size_t idx = (size_t)((p / 100.0) * (double)(n - 1));
    if (idx >= n) idx = n - 1;
    return arr[idx];
}

static void print_lat_stats(const char *prefix, uint64_t *arr, size_t n) {
    if (n == 0) {
        printf("%s_n=0\n", prefix);
        return;
    }
    qsort(arr, n, sizeof(uint64_t), cmp_u64);
    double sum = 0;
    for (size_t i = 0; i < n; i++) sum += (double)arr[i];
    printf("%s_avg_us=%.2f %s_p50_us=%.2f %s_p90_us=%.2f %s_p99_us=%.2f %s_p999_us=%.2f %s_p9999_us=%.2f %s_max_us=%.2f\n",
           prefix, (sum / n) / 1000.0,
           prefix, pct(arr, n, 50.0) / 1000.0,
           prefix, pct(arr, n, 90.0) / 1000.0,
           prefix, pct(arr, n, 99.0) / 1000.0,
           prefix, pct(arr, n, 99.9) / 1000.0,
           prefix, pct(arr, n, 99.99) / 1000.0,
           prefix, arr[n - 1] / 1000.0);
}

struct bench_cfg {
    const char *target;
    const char *mode_str;
    const char *ts_csv_path;
    enum bench_mode mode;
    int conc;
    int num_jobs;
    int num_mounts;
    int gc_batch;
    int run_sec;
    int warmup_sec;
    size_t bs;
    bool use_direct;
    bool use_datasync;
    bool use_rwf_dsync;
    bool use_single_issuer;
    bool use_sqpoll;
    int max_workers;
    int read_pct;
    uint64_t max_total_mb;
};

struct job_ctx {
    int job_id;
    const struct bench_cfg *cfg;
    pthread_barrier_t *barrier;
    _Atomic bool *global_stop;

    uint64_t completed_commits;
    uint64_t completed_reads;
    uint64_t gc_batches_done;
    uint64_t write_errors;
    uint64_t fsync_errors;
    uint64_t read_errors;
    uint64_t eio_errors;
    double main_cpu_us;

    uint64_t *tot_lats;
    uint64_t *wr_lats;
    uint64_t *fs_lats;
    uint64_t *rd_lats;
    size_t sample_cap;
    size_t n_tot, n_wr, n_fs, n_rd;
    uint64_t seen_tot, seen_wr, seen_fs, seen_rd;

    struct ts_bucket *ts_buckets;
    size_t max_bucket_seen;
};

static void *run_ring_job(void *arg) {
    struct job_ctx *jc = (struct job_ctx *)arg;
    const struct bench_cfg *cfg = jc->cfg;
    enum bench_mode mode = cfg->mode;
    int conc = cfg->conc;
    size_t bs = cfg->bs;

    /* Pin thread 1:1 to physical/logical core when running multi-ring scaling (-j > 1) */
    int ncpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (cfg->num_jobs > 1 && ncpus > 0) {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(jc->job_id % ncpus, &cpuset);
        pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset);
    }

    uint64_t rng = 0x9e3779b97f4a7c15ULL ^ ((uint64_t)(jc->job_id + 1) * 0xbf58476d1ce4e5b9ULL);

    bool is_raw = (mode == MODE_RAW_FUA || mode == MODE_RAW_WRITE);
    bool is_dsync = (mode == MODE_DSYNC_MULTI || mode == MODE_DSYNC_SINGLE);
    bool is_mixed = (mode == MODE_MIXED_RW);
    bool is_gc_uring = (mode == MODE_GROUP_COMMIT_URING);
    bool is_nofsync_ow = (mode == MODE_OVERWRITE_NOFSYNC_SGL);
    bool is_single_file = (mode == MODE_APPEND_SINGLE || mode == MODE_OAPPEND_SINGLE ||
                           mode == MODE_OVERWRITE_SINGLE || mode == MODE_DSYNC_SINGLE ||
                           mode == MODE_FALLOC_KEEP_SINGLE || mode == MODE_FALLOC_UNWRIT_SINGLE ||
                           mode == MODE_OVERWRITE_NOFSYNC_SGL || mode == MODE_GROUP_COMMIT_URING);
    bool is_overwrite = (mode == MODE_OVERWRITE_MULTI || mode == MODE_OVERWRITE_SINGLE ||
                         mode == MODE_FALLOC_UNWRIT_SINGLE || mode == MODE_OVERWRITE_NOFSYNC_SGL);

    uint64_t prealloc_size_single = 128ULL * 1024 * 1024;
    uint64_t prealloc_size_multi = 1024ULL * 1024;
    uint64_t prealloc_size_read = 128ULL * 1024 * 1024;
    uint64_t raw_max_off = 2048ULL * 1024 * 1024;

    int shared_fd = -1;
    int shared_read_fd = -1;
    int active_slots = is_gc_uring ? 2 : conc; /* Ping-pong or in-flight batch buffers for GC */
    if (is_gc_uring && conc < cfg->gc_batch) active_slots = 1;

    struct slot_ctx *slots = calloc((size_t)conc, sizeof(*slots));
    if (!slots) { perror("calloc slots"); return NULL; }

    char *init_buf = NULL;
    if (posix_memalign((void **)&init_buf, 4096, 1024 * 1024) != 0) {
        perror("posix_memalign init");
        free(slots);
        return NULL;
    }
    memset(init_buf, 0x5a, 1024 * 1024);

    int n_read_slots = 0;
    if (is_mixed) {
        n_read_slots = (conc * cfg->read_pct) / 100;
        if (n_read_slots < 1 && cfg->read_pct > 0) n_read_slots = 1;
        if (n_read_slots >= conc) n_read_slots = conc - 1;
    }

    char job_dir[512];
    if (cfg->num_mounts > 0)
        snprintf(job_dir, sizeof(job_dir), "%s%d", cfg->target, jc->job_id % cfg->num_mounts);
    else
        snprintf(job_dir, sizeof(job_dir), "%s", cfg->target);

    if (is_raw) {
        int flags = O_RDWR | O_DIRECT;
        if (mode == MODE_RAW_FUA && !cfg->use_rwf_dsync) flags |= O_DSYNC;
        shared_fd = open(cfg->target, flags);
        if (shared_fd < 0) { perror("open raw"); free(init_buf); free(slots); return NULL; }
    } else if (is_single_file) {
        char path[512];
        if (cfg->num_jobs == 1)
            snprintf(path, sizeof(path), "%s/bench_single.dat", job_dir);
        else
            snprintf(path, sizeof(path), "%s/bench_single_j%02d.dat", job_dir, jc->job_id);
        unlink(path);
        int flags = O_RDWR | O_CREAT | O_TRUNC;
        if (cfg->use_direct) flags |= O_DIRECT;
        if (mode == MODE_OAPPEND_SINGLE) flags |= O_APPEND;
        if (mode == MODE_DSYNC_SINGLE && !cfg->use_rwf_dsync) flags |= O_DSYNC;
        shared_fd = open(path, flags, 0644);
        if (shared_fd < 0) { perror("open single"); free(init_buf); free(slots); return NULL; }

        if (mode == MODE_OVERWRITE_SINGLE || mode == MODE_OVERWRITE_NOFSYNC_SGL) {
            for (uint64_t off = 0; off < prealloc_size_single; off += 1024 * 1024) {
                if (pwrite(shared_fd, init_buf, 1024 * 1024, (off_t)off) != 1024 * 1024) {
                    perror("pwrite prealloc single"); return NULL;
                }
            }
            fsync(shared_fd);
        } else if (mode == MODE_FALLOC_KEEP_SINGLE) {
            uint64_t fsz = (cfg->max_total_mb > 0 ? cfg->max_total_mb : 512ULL) * 1024ULL * 1024ULL;
            if (fallocate(shared_fd, FALLOC_FL_KEEP_SIZE, 0, (off_t)fsz) != 0) {
                perror("fallocate KEEP_SIZE"); return NULL;
            }
            fsync(shared_fd);
        } else if (mode == MODE_FALLOC_UNWRIT_SINGLE) {
            if (fallocate(shared_fd, 0, 0, (off_t)prealloc_size_single) != 0) {
                perror("fallocate unwritten"); return NULL;
            }
            fsync(shared_fd);
        }
    } else {
        if (is_mixed) {
            char rpath[512];
            snprintf(rpath, sizeof(rpath), "%s/bench_readpool_j%02d.dat", job_dir, jc->job_id);
            unlink(rpath);
            int rflags = O_RDWR | O_CREAT | O_TRUNC | O_DIRECT;
            shared_read_fd = open(rpath, rflags, 0644);
            if (shared_read_fd < 0) { perror("open readpool"); return NULL; }
            for (uint64_t off = 0; off < prealloc_size_read; off += 1024 * 1024) {
                if (pwrite(shared_read_fd, init_buf, 1024 * 1024, (off_t)off) != 1024 * 1024) {
                    perror("pwrite readpool"); return NULL;
                }
            }
            fsync(shared_read_fd);
        }
        for (int i = 0; i < conc; i++) {
            if (is_mixed && i < n_read_slots) {
                slots[i].is_read_slot = true;
                slots[i].read_fd = shared_read_fd;
                slots[i].fd = -1;
                slots[i].read_off = ((uint64_t)i * bs) % prealloc_size_read;
                continue;
            }
            char path[512];
            if (cfg->num_jobs == 1)
                snprintf(path, sizeof(path), "%s/bench_f_%04d.dat", job_dir, i);
            else
                snprintf(path, sizeof(path), "%s/bench_j%02d_f_%04d.dat", job_dir, jc->job_id, i);
            unlink(path);
            int flags = O_RDWR | O_CREAT | O_TRUNC;
            if (cfg->use_direct) flags |= O_DIRECT;
            if (mode == MODE_DSYNC_MULTI && !cfg->use_rwf_dsync) flags |= O_DSYNC;
            int fd = open(path, flags, 0644);
            if (fd < 0) { perror("open multi"); return NULL; }
            if (is_overwrite) {
                if (pwrite(fd, init_buf, prealloc_size_multi, 0) != (ssize_t)prealloc_size_multi) {
                    perror("pwrite prealloc multi"); return NULL;
                }
                fsync(fd);
            }
            slots[i].fd = fd;
        }
    }
    free(init_buf);

    int gc_b = cfg->gc_batch > 0 ? cfg->gc_batch : conc;
    if (is_gc_uring) {
        active_slots = conc / gc_b;
        if (active_slots < 1) { active_slots = 1; gc_b = conc; }
    }

    size_t alloc_bs = is_gc_uring ? (bs * (size_t)gc_b) : bs;
    for (int i = 0; i < conc; i++) {
        slots[i].id = i;
        if (is_raw || is_single_file) slots[i].fd = shared_fd;
        if (posix_memalign(&slots[i].buf, 4096, alloc_bs) != 0) {
            perror("posix_memalign slot"); return NULL;
        }
        memset(slots[i].buf, (char)(0x30 + (i & 0x3f)), alloc_bs);
        slots[i].batch_count = gc_b;
        if (mode == MODE_OVERWRITE_SINGLE || mode == MODE_FALLOC_UNWRIT_SINGLE ||
            mode == MODE_OVERWRITE_NOFSYNC_SGL || is_raw) {
            slots[i].next_off = ((uint64_t)(jc->job_id * conc + i) * bs) %
                                (is_raw ? raw_max_off : prealloc_size_single);
        } else {
            slots[i].next_off = 0;
        }
    }

    struct io_uring ring;
    struct io_uring_params params;
    memset(&params, 0, sizeof(params));
    if (cfg->use_sqpoll) {
        params.flags |= IORING_SETUP_SQPOLL;
        params.sq_thread_idle = 2000;
        if (cfg->use_single_issuer) params.flags |= IORING_SETUP_SINGLE_ISSUER;
    } else if (cfg->use_single_issuer) {
        params.flags |= IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
    }

    unsigned qd = (unsigned)(conc * 4);
    if (qd < 64) qd = 64;
    if (qd > 4096) qd = 4096;

    int ret = io_uring_queue_init_params(qd, &ring, &params);
    if (ret < 0) {
        fprintf(stderr, "io_uring_queue_init_params failed: %s\n", strerror(-ret));
        return NULL;
    }
    if (cfg->max_workers > 0) {
        unsigned int vals[2] = { (unsigned int)cfg->max_workers, (unsigned int)cfg->max_workers };
        io_uring_register_iowq_max_workers(&ring, vals);
    }

    uint64_t global_append_off = 0;
    uint64_t per_job_max_mb = (cfg->max_total_mb > 0) ? (cfg->max_total_mb / (uint64_t)cfg->num_jobs) : 0;
    if (cfg->max_total_mb > 0 && per_job_max_mb < 16) per_job_max_mb = 16;
    uint64_t max_bytes = (per_job_max_mb > 0) ? (per_job_max_mb * 1024ULL * 1024ULL) : UINT64_MAX;
    uint64_t total_bytes_written = 0;
    unsigned fsync_flags = cfg->use_datasync ? IORING_FSYNC_DATASYNC : 0;

    pthread_barrier_wait(jc->barrier);

    int inflight = 0;
    bool measuring = false;
    bool stopping = false;
    struct rusage ru_thr_start, ru_thr_end;
    memset(&ru_thr_start, 0, sizeof(ru_thr_start));
    memset(&ru_thr_end, 0, sizeof(ru_thr_end));

    uint64_t t_bench_start = now_ns();
    uint64_t t_warmup_end = t_bench_start + (uint64_t)cfg->warmup_sec * 1000000000ULL;
    uint64_t t_meas_start = 0;
    uint64_t t_stop_target = t_warmup_end + (uint64_t)cfg->run_sec * 1000000000ULL;

    #define GET_SQE_SAFE(var) do { \
        (var) = io_uring_get_sqe(&ring); \
        if (!(var)) { io_uring_submit(&ring); (var) = io_uring_get_sqe(&ring); } \
    } while (0)

    #define SUBMIT_SLOT(s) do { \
        (s)->start_ns = now_ns(); \
        (s)->write_done_ns = 0; \
        if ((s)->is_read_slot) { \
            struct io_uring_sqe *sqe_r; \
            GET_SQE_SAFE(sqe_r); \
            uint64_t roff = (xorshift64(&rng) % (prealloc_size_read / bs)) * bs; \
            io_uring_prep_read(sqe_r, (s)->read_fd, (s)->buf, (unsigned)bs, roff); \
            io_uring_sqe_set_data64(sqe_r, pack_ud((uint32_t)(s)->id, REQ_TYPE_READ)); \
            inflight += 1; \
        } else if (is_gc_uring) { \
            /* User-space Group Commit in io_uring: pack batch_count records contiguously */ \
            size_t b_bytes = bs * (size_t)(s)->batch_count; \
            uint64_t off = global_append_off; \
            global_append_off += b_bytes; \
            struct io_uring_sqe *sqe_w, *sqe_f; \
            GET_SQE_SAFE(sqe_w); \
            io_uring_prep_write(sqe_w, (s)->fd, (s)->buf, (unsigned)b_bytes, off); \
            sqe_w->flags |= IOSQE_IO_LINK; \
            io_uring_sqe_set_data64(sqe_w, pack_ud((uint32_t)(s)->id, REQ_TYPE_GC_WRITE)); \
            GET_SQE_SAFE(sqe_f); \
            io_uring_prep_fsync(sqe_f, (s)->fd, fsync_flags); \
            io_uring_sqe_set_data64(sqe_f, pack_ud((uint32_t)(s)->id, REQ_TYPE_GC_FSYNC)); \
            inflight += 2; \
            total_bytes_written += b_bytes; \
        } else { \
            uint64_t off = 0; \
            if (mode == MODE_APPEND_SINGLE || mode == MODE_DSYNC_SINGLE || mode == MODE_FALLOC_KEEP_SINGLE) { \
                off = global_append_off; \
                global_append_off += bs; \
            } else if (mode == MODE_OAPPEND_SINGLE) { \
                off = (uint64_t)-1; \
            } else if (mode == MODE_APPEND_MULTI || mode == MODE_DSYNC_MULTI || mode == MODE_MIXED_RW) { \
                off = (s)->next_off; \
                (s)->next_off += bs; \
            } else if (mode == MODE_OVERWRITE_MULTI) { \
                off = (s)->next_off; \
                (s)->next_off = ((s)->next_off + bs) % prealloc_size_multi; \
            } else if (mode == MODE_OVERWRITE_SINGLE || mode == MODE_FALLOC_UNWRIT_SINGLE || mode == MODE_OVERWRITE_NOFSYNC_SGL) { \
                off = (s)->next_off; \
                (s)->next_off = ((s)->next_off + (uint64_t)conc * bs) % prealloc_size_single; \
            } else if (is_raw) { \
                off = (s)->next_off; \
                (s)->next_off = ((s)->next_off + (uint64_t)(cfg->num_jobs * conc) * bs) % raw_max_off; \
            } \
            if (is_raw) { \
                struct io_uring_sqe *sqe; \
                GET_SQE_SAFE(sqe); \
                io_uring_prep_write(sqe, (s)->fd, (s)->buf, (unsigned)bs, off); \
                if (mode == MODE_RAW_FUA && cfg->use_rwf_dsync) sqe->rw_flags |= RWF_DSYNC; \
                io_uring_sqe_set_data64(sqe, pack_ud((uint32_t)(s)->id, REQ_TYPE_RAW)); \
                inflight += 1; \
            } else if (is_nofsync_ow) { \
                struct io_uring_sqe *sqe; \
                GET_SQE_SAFE(sqe); \
                io_uring_prep_write(sqe, (s)->fd, (s)->buf, (unsigned)bs, off); \
                io_uring_sqe_set_data64(sqe, pack_ud((uint32_t)(s)->id, REQ_TYPE_NOWAIT_OW)); \
                inflight += 1; \
            } else if (is_dsync) { \
                struct io_uring_sqe *sqe; \
                GET_SQE_SAFE(sqe); \
                io_uring_prep_write(sqe, (s)->fd, (s)->buf, (unsigned)bs, off); \
                if (cfg->use_rwf_dsync) sqe->rw_flags |= (cfg->use_datasync ? RWF_DSYNC : RWF_SYNC); \
                io_uring_sqe_set_data64(sqe, pack_ud((uint32_t)(s)->id, REQ_TYPE_DSYNC)); \
                inflight += 1; \
            } else { \
                struct io_uring_sqe *sqe_w, *sqe_f; \
                GET_SQE_SAFE(sqe_w); \
                io_uring_prep_write(sqe_w, (s)->fd, (s)->buf, (unsigned)bs, off); \
                sqe_w->flags |= IOSQE_IO_LINK; \
                io_uring_sqe_set_data64(sqe_w, pack_ud((uint32_t)(s)->id, REQ_TYPE_WRITE)); \
                GET_SQE_SAFE(sqe_f); \
                io_uring_prep_fsync(sqe_f, (s)->fd, fsync_flags); \
                io_uring_sqe_set_data64(sqe_f, pack_ud((uint32_t)(s)->id, REQ_TYPE_FSYNC)); \
                inflight += 2; \
            } \
            total_bytes_written += bs; \
        } \
    } while (0)

    int launch_cnt = is_gc_uring ? active_slots : conc;
    for (int i = 0; i < launch_cnt; i++) {
        SUBMIT_SLOT(&slots[i]);
    }
    io_uring_submit(&ring);

    if (cfg->warmup_sec == 0) {
        measuring = true;
        t_meas_start = now_ns();
        getrusage(RUSAGE_THREAD, &ru_thr_start);
    }

    while (inflight > 0) {
        struct io_uring_cqe *cqe;
        int wret = io_uring_submit_and_wait(&ring, 1);
        if (wret < 0 && wret != -EINTR) {
            fprintf(stderr, "io_uring_submit_and_wait: %s\n", strerror(-wret));
            break;
        }
        uint64_t ts = now_ns();
        if (!measuring && ts >= t_warmup_end) {
            measuring = true;
            t_meas_start = ts;
            getrusage(RUSAGE_THREAD, &ru_thr_start);
        }
        if (!stopping && (ts >= t_stop_target ||
                          atomic_load_explicit(jc->global_stop, memory_order_relaxed) ||
                          (!is_overwrite && !is_raw && total_bytes_written >= max_bytes))) {
            stopping = true;
            atomic_store_explicit(jc->global_stop, true, memory_order_relaxed);
            getrusage(RUSAGE_THREAD, &ru_thr_end);
        }

        unsigned head;
        unsigned count = 0;
        io_uring_for_each_cqe(&ring, head, cqe) {
            count++;
            inflight--;
            uint64_t ud = io_uring_cqe_get_data64(cqe);
            uint32_t sid = ud_slot(ud);
            uint32_t rtype = ud_type(ud);
            struct slot_ctx *s = &slots[sid];

            if (rtype == REQ_TYPE_WRITE || rtype == REQ_TYPE_GC_WRITE) {
                if (cqe->res < 0) {
                    jc->write_errors++;
                    if (cqe->res == -EIO) jc->eio_errors++;
                }
                s->write_done_ns = ts;
                if (measuring && !stopping && s->start_ns >= t_meas_start) {
                    record_sample_r(jc->wr_lats, jc->sample_cap, &jc->n_wr, &jc->seen_wr, &rng, ts - s->start_ns);
                }
            } else if (rtype == REQ_TYPE_FSYNC || rtype == REQ_TYPE_GC_FSYNC) {
                if (cqe->res < 0) {
                    jc->fsync_errors++;
                    if (cqe->res == -EIO) jc->eio_errors++;
                }
                if (measuring && !stopping) {
                    uint64_t items = (rtype == REQ_TYPE_GC_FSYNC) ? (uint64_t)s->batch_count : 1ULL;
                    jc->completed_commits += items;
                    if (rtype == REQ_TYPE_GC_FSYNC) jc->gc_batches_done++;
                    if (s->start_ns >= t_meas_start) {
                        uint64_t lat = ts - s->start_ns;
                        record_sample_r(jc->tot_lats, jc->sample_cap, &jc->n_tot, &jc->seen_tot, &rng, lat);
                        if (s->write_done_ns > 0) {
                            record_sample_r(jc->fs_lats, jc->sample_cap, &jc->n_fs, &jc->seen_fs, &rng, ts - s->write_done_ns);
                        }
                        if (jc->ts_buckets) {
                            size_t b_idx = (size_t)((ts - t_meas_start) / 10000000ULL); /* 10ms bucket */
                            if (b_idx < MAX_TS_BUCKETS) {
                                jc->ts_buckets[b_idx].ops += (uint32_t)items;
                                jc->ts_buckets[b_idx].sum_ns += lat;
                                if (lat > jc->ts_buckets[b_idx].max_ns)
                                    jc->ts_buckets[b_idx].max_ns = lat;
                                if (b_idx > jc->max_bucket_seen)
                                    jc->max_bucket_seen = b_idx;
                            }
                        }
                    }
                }
                if (!stopping) SUBMIT_SLOT(s);
            } else if (rtype == REQ_TYPE_RAW || rtype == REQ_TYPE_DSYNC || rtype == REQ_TYPE_NOWAIT_OW) {
                if (cqe->res < 0) {
                    jc->write_errors++;
                    if (cqe->res == -EIO) jc->eio_errors++;
                }
                if (measuring && !stopping) {
                    jc->completed_commits++;
                    if (s->start_ns >= t_meas_start) {
                        uint64_t lat = ts - s->start_ns;
                        record_sample_r(jc->tot_lats, jc->sample_cap, &jc->n_tot, &jc->seen_tot, &rng, lat);
                        if (jc->ts_buckets) {
                            size_t b_idx = (size_t)((ts - t_meas_start) / 10000000ULL);
                            if (b_idx < MAX_TS_BUCKETS) {
                                jc->ts_buckets[b_idx].ops++;
                                jc->ts_buckets[b_idx].sum_ns += lat;
                                if (lat > jc->ts_buckets[b_idx].max_ns)
                                    jc->ts_buckets[b_idx].max_ns = lat;
                                if (b_idx > jc->max_bucket_seen)
                                    jc->max_bucket_seen = b_idx;
                            }
                        }
                    }
                }
                if (!stopping) SUBMIT_SLOT(s);
            } else if (rtype == REQ_TYPE_READ) {
                if (cqe->res < 0) jc->read_errors++;
                if (measuring && !stopping) {
                    jc->completed_reads++;
                    if (s->start_ns >= t_meas_start) {
                        record_sample_r(jc->rd_lats, jc->sample_cap, &jc->n_rd, &jc->seen_rd, &rng, ts - s->start_ns);
                    }
                }
                if (!stopping) SUBMIT_SLOT(s);
            }
        }
        io_uring_cq_advance(&ring, count);
    }

    if (ru_thr_end.ru_utime.tv_sec == 0 && ru_thr_end.ru_stime.tv_sec == 0 &&
        ru_thr_end.ru_utime.tv_usec == 0 && ru_thr_end.ru_stime.tv_usec == 0) {
        getrusage(RUSAGE_THREAD, &ru_thr_end);
    }
    jc->main_cpu_us = (double)(ru_thr_end.ru_utime.tv_sec - ru_thr_start.ru_utime.tv_sec) * 1e6 +
                      (double)(ru_thr_end.ru_utime.tv_usec - ru_thr_start.ru_utime.tv_usec) +
                      (double)(ru_thr_end.ru_stime.tv_sec - ru_thr_start.ru_stime.tv_sec) * 1e6 +
                      (double)(ru_thr_end.ru_stime.tv_usec - ru_thr_start.ru_stime.tv_usec);

    io_uring_queue_exit(&ring);
    if (is_raw || is_single_file) {
        close(shared_fd);
    } else {
        for (int i = 0; i < conc; i++) {
            if (slots[i].fd >= 0) close(slots[i].fd);
        }
        if (shared_read_fd >= 0) close(shared_read_fd);
    }
    for (int i = 0; i < conc; i++) free(slots[i].buf);
    free(slots);
    return NULL;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s -d <dir|dev> -m <mode> [-c concurrency] [-j num_rings] [-t sec] [-W warmup]\n"
            "          [-b bs] [-o O_DIRECT] [-f datasync] [-D RWF_DSYNC] [-S single_issuer] [-Q sqpoll]\n"
            "          [-F max_mb (0=unlimited)] [-w max_workers] [-r read_pct] [-B gc_batch] [-T ts_csv]\n"
            "Modes: append_multi, append_single, oappend_single, overwrite_multi, overwrite_single,\n"
            "       falloc_keep_single, falloc_unwrit_single, overwrite_nofsync_single, group_commit_uring,\n"
            "       dsync_multi, dsync_single, mixed_rw, raw_fua, raw_write\n",
            prog);
    exit(1);
}

int main(int argc, char **argv) {
    struct bench_cfg cfg = {
        .target = "/mnt/test",
        .mode_str = "append_multi",
        .ts_csv_path = NULL,
        .conc = 64,
        .num_jobs = 1,
        .num_mounts = 0,
        .gc_batch = 16,
        .run_sec = 5,
        .warmup_sec = 1,
        .bs = 4096,
        .use_direct = false,
        .use_datasync = false,
        .use_rwf_dsync = false,
        .use_single_issuer = true,
        .use_sqpoll = false,
        .max_workers = 0,
        .read_pct = 80,
        .max_total_mb = 3000
    };

    int opt;
    while ((opt = getopt(argc, argv, "d:m:c:j:M:t:W:b:ofDS:QF:w:r:B:T:")) != -1) {
        switch (opt) {
        case 'd': cfg.target = optarg; break;
        case 'm': cfg.mode_str = optarg; break;
        case 'c': cfg.conc = atoi(optarg); break;
        case 'j': cfg.num_jobs = atoi(optarg); break;
        case 'M': cfg.num_mounts = atoi(optarg); break;
        case 't': cfg.run_sec = atoi(optarg); break;
        case 'W': cfg.warmup_sec = atoi(optarg); break;
        case 'b': cfg.bs = (size_t)atoi(optarg); break;
        case 'o': cfg.use_direct = true; break;
        case 'f': cfg.use_datasync = true; break;
        case 'D': cfg.use_rwf_dsync = true; break;
        case 'S': cfg.use_single_issuer = (atoi(optarg) != 0); break;
        case 'Q': cfg.use_sqpoll = true; break;
        case 'F': cfg.max_total_mb = (uint64_t)atoll(optarg); break;
        case 'w': cfg.max_workers = atoi(optarg); break;
        case 'r': cfg.read_pct = atoi(optarg); break;
        case 'B': cfg.gc_batch = atoi(optarg); break;
        case 'T': cfg.ts_csv_path = optarg; break;
        default: usage(argv[0]);
        }
    }

    if (strcmp(cfg.mode_str, "append_multi") == 0) cfg.mode = MODE_APPEND_MULTI;
    else if (strcmp(cfg.mode_str, "append_single") == 0) cfg.mode = MODE_APPEND_SINGLE;
    else if (strcmp(cfg.mode_str, "oappend_single") == 0) cfg.mode = MODE_OAPPEND_SINGLE;
    else if (strcmp(cfg.mode_str, "overwrite_multi") == 0) cfg.mode = MODE_OVERWRITE_MULTI;
    else if (strcmp(cfg.mode_str, "overwrite_single") == 0) cfg.mode = MODE_OVERWRITE_SINGLE;
    else if (strcmp(cfg.mode_str, "falloc_keep_single") == 0) cfg.mode = MODE_FALLOC_KEEP_SINGLE;
    else if (strcmp(cfg.mode_str, "falloc_unwrit_single") == 0) cfg.mode = MODE_FALLOC_UNWRIT_SINGLE;
    else if (strcmp(cfg.mode_str, "overwrite_nofsync_single") == 0) cfg.mode = MODE_OVERWRITE_NOFSYNC_SGL;
    else if (strcmp(cfg.mode_str, "group_commit_uring") == 0) cfg.mode = MODE_GROUP_COMMIT_URING;
    else if (strcmp(cfg.mode_str, "dsync_multi") == 0) cfg.mode = MODE_DSYNC_MULTI;
    else if (strcmp(cfg.mode_str, "dsync_single") == 0) cfg.mode = MODE_DSYNC_SINGLE;
    else if (strcmp(cfg.mode_str, "mixed_rw") == 0) cfg.mode = MODE_MIXED_RW;
    else if (strcmp(cfg.mode_str, "raw_fua") == 0) cfg.mode = MODE_RAW_FUA;
    else if (strcmp(cfg.mode_str, "raw_write") == 0) cfg.mode = MODE_RAW_WRITE;
    else usage(argv[0]);

    if (cfg.conc < 1 || cfg.conc > 1024 || cfg.num_jobs < 1 || cfg.num_jobs > 128) {
        fprintf(stderr, "Invalid concurrency %d or jobs %d\n", cfg.conc, cfg.num_jobs);
        return 1;
    }

    bool is_mixed = (cfg.mode == MODE_MIXED_RW);
    bool is_raw = (cfg.mode == MODE_RAW_FUA || cfg.mode == MODE_RAW_WRITE);
    bool is_dsync = (cfg.mode == MODE_DSYNC_MULTI || cfg.mode == MODE_DSYNC_SINGLE);
    bool is_nofsync_ow = (cfg.mode == MODE_OVERWRITE_NOFSYNC_SGL);

    size_t per_job_cap = MAX_SAMPLES / (size_t)cfg.num_jobs;
    if (per_job_cap < 10000) per_job_cap = 10000;

    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, (unsigned)(cfg.num_jobs + 1));
    _Atomic bool global_stop = false;

    struct job_ctx *jobs = calloc((size_t)cfg.num_jobs, sizeof(*jobs));
    pthread_t *tids = calloc((size_t)cfg.num_jobs, sizeof(*tids));
    if (!jobs || !tids) { perror("calloc jobs"); return 1; }

    for (int j = 0; j < cfg.num_jobs; j++) {
        jobs[j].job_id = j;
        jobs[j].cfg = &cfg;
        jobs[j].barrier = &barrier;
        jobs[j].global_stop = &global_stop;
        jobs[j].sample_cap = per_job_cap;
        jobs[j].tot_lats = malloc(per_job_cap * sizeof(uint64_t));
        jobs[j].wr_lats  = malloc(per_job_cap * sizeof(uint64_t));
        jobs[j].fs_lats  = malloc(per_job_cap * sizeof(uint64_t));
        jobs[j].rd_lats  = is_mixed ? malloc(per_job_cap * sizeof(uint64_t)) : NULL;
        jobs[j].ts_buckets = cfg.ts_csv_path ? calloc(MAX_TS_BUCKETS, sizeof(struct ts_bucket)) : NULL;
        if (pthread_create(&tids[j], NULL, run_ring_job, &jobs[j]) != 0) {
            perror("pthread_create");
            return 1;
        }
    }

    /* Synchronize all ring workers after file preallocation finishes */
    pthread_barrier_wait(&barrier);
    if (cfg.warmup_sec > 0) {
        usleep((useconds_t)(cfg.warmup_sec * 1000000ULL));
    }

    struct proc_stat_snap st_start, st_end;
    struct rusage ru_proc_start, ru_proc_end;
    uint64_t t_meas_start = now_ns();
    read_proc_stat(&st_start);
    getrusage(RUSAGE_SELF, &ru_proc_start);

    uint64_t t_target = t_meas_start + (uint64_t)cfg.run_sec * 1000000000ULL;
    int max_threads = cfg.num_jobs;
    while (!atomic_load_explicit(&global_stop, memory_order_relaxed) && now_ns() < t_target) {
        usleep(10000);
        FILE *sf = fopen("/proc/self/status", "r");
        if (sf) {
            char lbuf[256];
            while (fgets(lbuf, sizeof(lbuf), sf)) {
                if (strncmp(lbuf, "Threads:", 8) == 0) {
                    int cur_t = atoi(lbuf + 8);
                    /* Subtract main monitor thread when num_jobs >= 1 so single-job stays 1 for zero-punt! */
                    int worker_t = (cur_t > 1) ? (cur_t - 1) : 1;
                    if (worker_t > max_threads) max_threads = worker_t;
                    break;
                }
            }
            fclose(sf);
        }
    }
    atomic_store_explicit(&global_stop, true, memory_order_relaxed);
    uint64_t t_meas_end = now_ns();
    read_proc_stat(&st_end);
    getrusage(RUSAGE_SELF, &ru_proc_end);

    for (int j = 0; j < cfg.num_jobs; j++) {
        pthread_join(tids[j], NULL);
    }

    uint64_t completed_commits = 0, completed_reads = 0;
    uint64_t write_errors = 0, fsync_errors = 0, read_errors = 0, eio_errors = 0;
    double main_cpu_us = 0;
    size_t n_tot = 0, n_wr = 0, n_fs = 0, n_rd = 0;
    for (int j = 0; j < cfg.num_jobs; j++) {
        completed_commits += jobs[j].completed_commits;
        completed_reads   += jobs[j].completed_reads;
        write_errors      += jobs[j].write_errors;
        fsync_errors      += jobs[j].fsync_errors;
        read_errors       += jobs[j].read_errors;
        eio_errors        += jobs[j].eio_errors;
        main_cpu_us       += jobs[j].main_cpu_us;
        n_tot             += jobs[j].n_tot;
        n_wr              += jobs[j].n_wr;
        n_fs              += jobs[j].n_fs;
        n_rd              += jobs[j].n_rd;
    }

    uint64_t *all_tot = malloc((n_tot ? n_tot : 1) * sizeof(uint64_t));
    uint64_t *all_wr  = malloc((n_wr  ? n_wr  : 1) * sizeof(uint64_t));
    uint64_t *all_fs  = malloc((n_fs  ? n_fs  : 1) * sizeof(uint64_t));
    uint64_t *all_rd  = is_mixed ? malloc((n_rd ? n_rd : 1) * sizeof(uint64_t)) : NULL;
    size_t ot = 0, ow = 0, of = 0, or_ = 0;
    for (int j = 0; j < cfg.num_jobs; j++) {
        if (jobs[j].n_tot) { memcpy(all_tot + ot, jobs[j].tot_lats, jobs[j].n_tot * sizeof(uint64_t)); ot += jobs[j].n_tot; }
        if (jobs[j].n_wr)  { memcpy(all_wr  + ow, jobs[j].wr_lats,  jobs[j].n_wr  * sizeof(uint64_t)); ow += jobs[j].n_wr; }
        if (jobs[j].n_fs)  { memcpy(all_fs  + of, jobs[j].fs_lats,  jobs[j].n_fs  * sizeof(uint64_t)); of += jobs[j].n_fs; }
        if (is_mixed && jobs[j].n_rd) { memcpy(all_rd + or_, jobs[j].rd_lats, jobs[j].n_rd * sizeof(uint64_t)); or_ += jobs[j].n_rd; }
    }

    double elapsed_s = (double)(t_meas_end - t_meas_start) / 1e9;
    double throughput = (elapsed_s > 0) ? ((double)completed_commits / elapsed_s) : 0.0;
    double read_throughput = (elapsed_s > 0) ? ((double)completed_reads / elapsed_s) : 0.0;

    long clk_tck = sysconf(_SC_CLK_TCK);
    uint64_t d_user  = st_end.user    - st_start.user;
    uint64_t d_nice  = st_end.nice    - st_start.nice;
    uint64_t d_sys   = st_end.sys     - st_start.sys;
    uint64_t d_irq   = st_end.irq     - st_start.irq;
    uint64_t d_sirq  = st_end.softirq - st_start.softirq;
    uint64_t d_idle  = st_end.idle    - st_start.idle;
    uint64_t d_iow   = st_end.iowait  - st_start.iowait;
    uint64_t d_steal = st_end.steal   - st_start.steal;
    uint64_t d_busy_ticks = d_user + d_nice + d_sys + d_irq + d_sirq;
    uint64_t d_all_ticks  = d_busy_ticks + d_idle + d_iow + d_steal;
    double sys_cpu_us   = ((double)d_busy_ticks / (double)clk_tck) * 1e6;
    double cpu_util_pct = (d_all_ticks > 0) ? (100.0 * (double)d_busy_ticks / (double)d_all_ticks) : 0.0;
    double steal_pct    = (d_all_ticks > 0) ? (100.0 * (double)d_steal / (double)d_all_ticks) : 0.0;

    double proc_cpu_us = (double)(ru_proc_end.ru_utime.tv_sec - ru_proc_start.ru_utime.tv_sec) * 1e6 +
                         (double)(ru_proc_end.ru_utime.tv_usec - ru_proc_start.ru_utime.tv_usec) +
                         (double)(ru_proc_end.ru_stime.tv_sec - ru_proc_start.ru_stime.tv_sec) * 1e6 +
                         (double)(ru_proc_end.ru_stime.tv_usec - ru_proc_start.ru_stime.tv_usec);
    double iowq_cpu_us = proc_cpu_us - main_cpu_us;
    if (iowq_cpu_us < 0) iowq_cpu_us = 0;

    double total_cpu_us = (sys_cpu_us > proc_cpu_us) ? sys_cpu_us : proc_cpu_us;
    double other_cpu_us = total_cpu_us - proc_cpu_us;
    if (other_cpu_us < 0) other_cpu_us = 0;
    uint64_t d_ctxt = st_end.ctxt - st_start.ctxt;

    uint64_t total_ops = completed_commits + completed_reads;

    printf("RESULT mode=%s jobs=%d conc=%d direct=%d datasync=%d rwf_dsync=%d single_issuer=%d sqpoll=%d threads=%d elapsed_s=%.3f commits=%lu throughput_ops=%.1f reads=%lu read_ops=%.1f write_err=%lu fsync_err=%lu read_err=%lu eio_err=%lu\n",
           cfg.mode_str, cfg.num_jobs, cfg.conc, cfg.use_direct, cfg.use_datasync, cfg.use_rwf_dsync,
           cfg.use_single_issuer, cfg.use_sqpoll, max_threads, elapsed_s,
           completed_commits, throughput, completed_reads, read_throughput,
           write_errors, fsync_errors, read_errors, eio_errors);
    printf("CPU total_cpu_util_pct=%.1f steal_pct=%.2f total_us_op=%.2f proc_us_op=%.2f main_us_op=%.2f iowq_us_op=%.2f other_sys_us_op=%.2f iowq_cpu_pct=%.1f iowq_proc_pct=%.1f ctxt_per_op=%.2f ctxt_per_sec=%.0f\n",
           cpu_util_pct, steal_pct,
           total_ops ? total_cpu_us / total_ops : 0.0,
           total_ops ? proc_cpu_us / total_ops : 0.0,
           total_ops ? main_cpu_us / total_ops : 0.0,
           total_ops ? iowq_cpu_us / total_ops : 0.0,
           total_ops ? other_cpu_us / total_ops : 0.0,
           total_cpu_us > 0 ? (100.0 * iowq_cpu_us / total_cpu_us) : 0.0,
           proc_cpu_us > 0 ? (100.0 * iowq_cpu_us / proc_cpu_us) : 0.0,
           total_ops ? (double)d_ctxt / total_ops : 0.0,
           elapsed_s > 0 ? (double)d_ctxt / elapsed_s : 0.0);

    print_lat_stats("TOTAL", all_tot, n_tot);
    if (!is_raw && !is_dsync && !is_nofsync_ow) {
        print_lat_stats("WRITE", all_wr, n_wr);
        print_lat_stats("FSYNC", all_fs, n_fs);
    }
    if (is_mixed) {
        print_lat_stats("READ", all_rd, n_rd);
    }

    if (cfg.ts_csv_path) {
        FILE *tf = fopen(cfg.ts_csv_path, "w");
        if (tf) {
            fprintf(tf, "time_ms,ops,avg_lat_us,max_lat_us\n");
            size_t max_b = 0;
            for (int j = 0; j < cfg.num_jobs; j++) {
                if (jobs[j].max_bucket_seen > max_b) max_b = jobs[j].max_bucket_seen;
            }
            for (size_t b = 0; b <= max_b && b < MAX_TS_BUCKETS; b++) {
                uint32_t ops = 0;
                uint64_t sum_ns = 0, max_ns = 0;
                for (int j = 0; j < cfg.num_jobs; j++) {
                    ops += jobs[j].ts_buckets[b].ops;
                    sum_ns += jobs[j].ts_buckets[b].sum_ns;
                    if (jobs[j].ts_buckets[b].max_ns > max_ns)
                        max_ns = jobs[j].ts_buckets[b].max_ns;
                }
                double avg_us = ops ? ((double)sum_ns / (double)ops) / 1000.0 : 0.0;
                fprintf(tf, "%zu,%u,%.2f,%.2f\n", b * 10, ops, avg_us, (double)max_ns / 1000.0);
            }
            fclose(tf);
            printf("TIMESERIES saved=%s buckets=%zu\n", cfg.ts_csv_path, max_b + 1);
        }
    }

    for (int j = 0; j < cfg.num_jobs; j++) {
        free(jobs[j].tot_lats);
        free(jobs[j].wr_lats);
        free(jobs[j].fs_lats);
        free(jobs[j].rd_lats);
        free(jobs[j].ts_buckets);
    }
    free(jobs);
    free(tids);
    free(all_tot);
    free(all_wr);
    free(all_fs);
    free(all_rd);
    pthread_barrier_destroy(&barrier);
    return 0;
}
