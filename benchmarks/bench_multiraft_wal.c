#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/*
 * bench_multiraft_wal.c - Phase 5 Real-Application Benchmark:
 * Thread-per-Core Multi-Raft Asynchronous WAL Engine (TiKV / CockroachDB / Redpanda style).
 *
 * Architecture:
 *   - N worker cores pinned 1:1 to CPUs [0..N-1], managing G Raft Groups total
 *     (G/N Raft Groups per core).
 *   - Each Raft Group owns an independent append-only WAL segment file (or shared
 *     per-core WAL log with -S) storing real 64-byte Raft WAL Entry Headers
 *     (magic, term, index, group_id, payload_len, crc32c) + payload padded to 4KiB.
 *   - Backends:
 *       1) io_uring: 1 ring per core (SINGLE_ISSUER | DEFER_TASKRUN), concurrent
 *          IOSQE_IO_LINK(WRITE -> FDATASYNC) across all Raft Groups on that core.
 *          Runs IDENTICAL userspace binary on Vanilla Linux 7.3 vs AsyncCommit!
 *       2) pthreads: Traditional synchronous threadpool (1 pthread per Raft Group
 *          calling pwrite + fdatasync) for realistic baseline comparison.
 */

#define WAL_MAGIC 0x5241465457414C31ULL /* "RAFTWAL1" */
#define MAX_SAMPLES_PER_THREAD 200000

struct raft_wal_hdr {
    uint64_t magic;
    uint64_t term;
    uint64_t index;
    uint32_t group_id;
    uint32_t payload_len;
    uint32_t crc32c;
    uint32_t reserved;
    uint8_t  pad[32];
};

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint32_t crc32c_table[256];
static void init_crc32c(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (0x82F63B78U ^ (c >> 1)) : (c >> 1);
        crc32c_table[i] = c;
    }
}
static inline uint32_t calc_crc32c(const uint8_t *buf, size_t len) {
    uint32_t c = ~0U;
    for (size_t i = 0; i < len; i++)
        c = crc32c_table[(c ^ buf[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

struct proc_stat_snap {
    uint64_t total_jiffies;
    uint64_t idle_jiffies;
    uint64_t steal_jiffies;
    uint64_t ctxt;
};

static void read_proc_stat(struct proc_stat_snap *s) {
    memset(s, 0, sizeof(*s));
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "cpu ", 4) == 0) {
            unsigned long long u, n, sy, id, io, ir, si, st;
            if (sscanf(line + 4, "%llu %llu %llu %llu %llu %llu %llu %llu",
                       &u, &n, &sy, &id, &io, &ir, &si, &st) == 8) {
                s->total_jiffies = u + n + sy + id + io + ir + si + st;
                s->idle_jiffies = id + io;
                s->steal_jiffies = st;
            }
        } else if (strncmp(line, "ctxt ", 5) == 0) {
            unsigned long long c = 0;
            if (sscanf(line + 5, "%llu", &c) == 1) s->ctxt = c;
        }
    }
    fclose(f);
}

struct raft_group {
    uint32_t gid;
    int fd;
    uint64_t term;
    uint64_t index;
    uint64_t next_off;
    uint64_t start_ns;
    uint8_t *buf;
};

struct core_worker_arg {
    int core_id;
    int num_cores;
    int num_groups_local;
    int first_gid;
    const char *dir;
    size_t rec_size;
    int warmup_sec;
    int run_sec;
    uint64_t max_bytes_per_core;
    bool shared_per_core_wal;
    bool use_datasync;
    bool use_direct;
    uint64_t commits;
    uint64_t errors;
    double elapsed_s;
    uint64_t *lats;
    size_t n_lats;
    uint64_t seen_lats;
};

static inline void prepare_raft_entry(struct raft_group *g, size_t rec_size) {
    struct raft_wal_hdr *h = (struct raft_wal_hdr *)g->buf;
    h->magic = WAL_MAGIC;
    h->term = g->term;
    h->index = ++g->index;
    h->group_id = g->gid;
    h->payload_len = (uint32_t)(rec_size - sizeof(*h));
    h->reserved = 0;
    /* Stamp unique sequence into payload tail & compute real CRC32C */
    *(uint64_t *)(g->buf + sizeof(*h)) = h->index ^ ((uint64_t)g->gid << 32);
    h->crc32c = calc_crc32c(g->buf + sizeof(*h), h->payload_len);
}

static void *uring_core_worker(void *argp) {
    struct core_worker_arg *a = (struct core_worker_arg *)argp;

    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(a->core_id, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);

    int ng = a->num_groups_local;
    struct raft_group *groups = calloc((size_t)ng, sizeof(*groups));
    if (!groups) { perror("calloc groups"); return NULL; }

    int shared_fd = -1;
    uint64_t shared_off = 0;
    int oflags = O_RDWR | O_CREAT | O_TRUNC | (a->use_direct ? O_DIRECT : 0);

    if (a->shared_per_core_wal) {
        char path[256];
        snprintf(path, sizeof(path), "%s/raft_core%02d_shared.wal", a->dir, a->core_id);
        unlink(path);
        shared_fd = open(path, oflags, 0644);
        if (shared_fd < 0) { perror("open shared wal"); return NULL; }
    }

    for (int i = 0; i < ng; i++) {
        groups[i].gid = (uint32_t)(a->first_gid + i);
        groups[i].term = 1;
        groups[i].index = 0;
        groups[i].next_off = 0;
        if (posix_memalign((void **)&groups[i].buf, 4096, a->rec_size) != 0) {
            perror("posix_memalign"); return NULL;
        }
        memset(groups[i].buf, (char)(0x41 + (i % 26)), a->rec_size);
        if (a->shared_per_core_wal) {
            groups[i].fd = shared_fd;
        } else {
            char path[256];
            snprintf(path, sizeof(path), "%s/raft_c%02d_g%04u.wal",
                     a->dir, a->core_id, groups[i].gid);
            unlink(path);
            groups[i].fd = open(path, oflags, 0644);
            if (groups[i].fd < 0) { perror("open group wal"); return NULL; }
        }
    }

    struct io_uring ring;
    struct io_uring_params params;
    memset(&params, 0, sizeof(params));
    params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
    unsigned qd = (unsigned)(ng * 4);
    if (qd < 64) qd = 64;
    if (qd > 4096) qd = 4096;
    if (io_uring_queue_init_params(qd, &ring, &params) < 0) {
        perror("io_uring_queue_init_params"); return NULL;
    }

    a->lats = malloc(MAX_SAMPLES_PER_THREAD * sizeof(uint64_t));
    a->n_lats = 0;
    a->seen_lats = 0;
    uint64_t rng = 0x9E3779B97F4A7C15ULL ^ (uint64_t)(a->core_id + 1);
    unsigned fsync_flags = a->use_datasync ? IORING_FSYNC_DATASYNC : 0;

    int inflight = 0;
    uint64_t bytes_written = 0;
    bool measuring = (a->warmup_sec == 0);
    bool stopping = false;
    uint64_t t0 = now_ns();
    uint64_t t_warm = t0 + (uint64_t)a->warmup_sec * 1000000000ULL;
    uint64_t t_stop = t_warm + (uint64_t)a->run_sec * 1000000000ULL;
    uint64_t t_meas_start = measuring ? t0 : 0, t_meas_end = 0;

    #define SUBMIT_GROUP(idx) do { \
        struct raft_group *_g = &groups[(idx)]; \
        prepare_raft_entry(_g, a->rec_size); \
        uint64_t _off; \
        if (a->shared_per_core_wal) { _off = shared_off; shared_off += a->rec_size; } \
        else { _off = _g->next_off; _g->next_off += a->rec_size; } \
        _g->start_ns = now_ns(); \
        struct io_uring_sqe *_w = io_uring_get_sqe(&ring); \
        if (!_w) { io_uring_submit(&ring); _w = io_uring_get_sqe(&ring); } \
        io_uring_prep_write(_w, _g->fd, _g->buf, (unsigned)a->rec_size, _off); \
        _w->flags |= IOSQE_IO_LINK; \
        io_uring_sqe_set_data64(_w, ((uint64_t)(idx) << 2) | 1ULL); \
        struct io_uring_sqe *_f = io_uring_get_sqe(&ring); \
        if (!_f) { io_uring_submit(&ring); _f = io_uring_get_sqe(&ring); } \
        io_uring_prep_fsync(_f, _g->fd, fsync_flags); \
        io_uring_sqe_set_data64(_f, ((uint64_t)(idx) << 2) | 2ULL); \
        inflight += 2; \
        bytes_written += a->rec_size; \
    } while (0)

    for (int i = 0; i < ng; i++) SUBMIT_GROUP(i);
    io_uring_submit(&ring);

    while (inflight > 0) {
        int r = io_uring_submit_and_wait(&ring, 1);
        if (r < 0 && r != -EINTR) break;
        uint64_t ts = now_ns();
        if (!measuring && ts >= t_warm) {
            measuring = true;
            t_meas_start = ts;
        }
        if (!stopping && (ts >= t_stop || bytes_written >= a->max_bytes_per_core)) {
            stopping = true;
            t_meas_end = ts;
        }

        struct io_uring_cqe *cqe;
        unsigned head, cnt = 0;
        io_uring_for_each_cqe(&ring, head, cqe) {
            uint64_t ud = io_uring_cqe_get_data64(cqe);
            uint32_t idx = (uint32_t)(ud >> 2);
            uint32_t kind = (uint32_t)(ud & 3ULL);
            inflight--;
            cnt++;
            if (kind == 1) {
                if (cqe->res != (int)a->rec_size) a->errors++;
            } else if (kind == 2) {
                if (cqe->res < 0) a->errors++;
                if (measuring && !stopping) {
                    a->commits++;
                    uint64_t lat = ts - groups[idx].start_ns;
                    a->seen_lats++;
                    if (a->n_lats < MAX_SAMPLES_PER_THREAD) {
                        a->lats[a->n_lats++] = lat;
                    } else {
                        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
                        uint64_t j = rng % a->seen_lats;
                        if (j < MAX_SAMPLES_PER_THREAD) a->lats[j] = lat;
                    }
                }
                if (!stopping) SUBMIT_GROUP(idx);
            }
        }
        io_uring_cq_advance(&ring, cnt);
    }

    if (t_meas_end == 0) t_meas_end = now_ns();
    a->elapsed_s = (double)(t_meas_end - t_meas_start) / 1e9;

    io_uring_queue_exit(&ring);
    if (a->shared_per_core_wal) close(shared_fd);
    for (int i = 0; i < ng; i++) {
        if (!a->shared_per_core_wal) close(groups[i].fd);
        free(groups[i].buf);
    }
    free(groups);
    return NULL;
}

/* Synchronous pthreads backend (1 pthread per Raft Group) */
struct pthr_group_arg {
    uint32_t gid;
    const char *dir;
    size_t rec_size;
    int warmup_sec;
    int run_sec;
    uint64_t max_bytes;
    bool use_datasync;
    bool use_direct;
    int shared_fd;
    uint64_t *shared_off_ptr;
    uint64_t commits;
    uint64_t errors;
    double elapsed_s;
    uint64_t *lats;
    size_t n_lats;
};

static void *pthread_group_worker(void *argp) {
    struct pthr_group_arg *p = (struct pthr_group_arg *)argp;
    int oflags = O_RDWR | O_CREAT | O_TRUNC | (p->use_direct ? O_DIRECT : 0);
    int fd = p->shared_fd;
    if (fd < 0) {
        char path[256];
        snprintf(path, sizeof(path), "%s/raft_pt_g%04u.wal", p->dir, p->gid);
        unlink(path);
        fd = open(path, oflags, 0644);
        if (fd < 0) { perror("open pthr wal"); return NULL; }
    }
    struct raft_group g = { .gid = p->gid, .fd = fd, .term = 1, .index = 0, .next_off = 0 };
    if (posix_memalign((void **)&g.buf, 4096, p->rec_size) != 0) return NULL;
    memset(g.buf, 0x55, p->rec_size);

    size_t cap = 40000;
    p->lats = malloc(cap * sizeof(uint64_t));
    p->n_lats = 0;
    uint64_t seen = 0, rng = 0x123456789ABCDEFULL ^ p->gid;

    uint64_t t0 = now_ns();
    uint64_t t_warm = t0 + (uint64_t)p->warmup_sec * 1000000000ULL;
    uint64_t t_stop = t_warm + (uint64_t)p->run_sec * 1000000000ULL;
    uint64_t t_ms = 0, bytes = 0;
    bool measuring = (p->warmup_sec == 0);
    if (measuring) t_ms = t0;

    for (;;) {
        uint64_t ts0 = now_ns();
        if (!measuring && ts0 >= t_warm) { measuring = true; t_ms = ts0; }
        if (ts0 >= t_stop || bytes >= p->max_bytes) break;

        prepare_raft_entry(&g, p->rec_size);
        uint64_t off;
        if (p->shared_off_ptr) {
            off = __atomic_fetch_add(p->shared_off_ptr, p->rec_size, __ATOMIC_RELAXED);
        } else {
            off = g.next_off;
            g.next_off += p->rec_size;
        }
        ssize_t w = pwrite(fd, g.buf, p->rec_size, (off_t)off);
        int f = p->use_datasync ? fdatasync(fd) : fsync(fd);
        uint64_t ts1 = now_ns();
        bytes += p->rec_size;

        if (w != (ssize_t)p->rec_size || f < 0) p->errors++;
        if (measuring) {
            p->commits++;
            seen++;
            uint64_t lat = ts1 - ts0;
            if (p->n_lats < cap) p->lats[p->n_lats++] = lat;
            else {
                rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
                uint64_t j = rng % seen;
                if (j < cap) p->lats[j] = lat;
            }
        }
    }
    uint64_t t_end = now_ns();
    p->elapsed_s = (double)(t_end - t_ms) / 1e9;
    if (p->shared_fd < 0) close(fd);
    free(g.buf);
    return NULL;
}

int main(int argc, char **argv) {
    const char *dir = "/mnt/test";
    const char *backend = "io_uring";
    int num_cores = 1;
    int num_groups = 64;
    size_t rec_size = 4096;
    int warmup_sec = 1;
    int run_sec = 3;
    uint64_t max_total_mb = 2600;
    bool shared_per_core = false;
    bool use_datasync = true;
    bool use_direct = true;

    int opt;
    while ((opt = getopt(argc, argv, "d:b:n:g:s:W:t:F:Sfb")) != -1) {
        switch (opt) {
        case 'd': dir = optarg; break;
        case 'b': backend = optarg; break;
        case 'n': num_cores = atoi(optarg); break;
        case 'g': num_groups = atoi(optarg); break;
        case 's': rec_size = (size_t)atoll(optarg); break;
        case 'W': warmup_sec = atoi(optarg); break;
        case 't': run_sec = atoi(optarg); break;
        case 'F': max_total_mb = (uint64_t)atoll(optarg); break;
        case 'S': shared_per_core = true; break;
        case 'f': use_datasync = false; break;
        default:
            fprintf(stderr, "Usage: %s -d dir -b io_uring|pthreads -n cores -g groups -s bytes -W warm -t sec -F maxMB [-S shared_wal] [-f full_fsync]\n", argv[0]);
            return 1;
        }
    }
    if (rec_size < 4096 || (rec_size & 4095)) {
        fprintf(stderr, "rec_size must be multiple of 4096\n"); return 1;
    }
    init_crc32c();

    struct proc_stat_snap st0, st1;
    struct rusage ru0, ru1;
    read_proc_stat(&st0);
    getrusage(RUSAGE_SELF, &ru0);
    uint64_t wall0 = now_ns();

    uint64_t total_commits = 0, total_errors = 0;
    double wall_meas = (double)run_sec;
    uint64_t *all_lats = NULL;
    size_t all_n = 0;

    if (strcmp(backend, "io_uring") == 0) {
        pthread_t *tids = calloc((size_t)num_cores, sizeof(pthread_t));
        struct core_worker_arg *args = calloc((size_t)num_cores, sizeof(*args));
        int base_g = num_groups / num_cores;
        int rem_g = num_groups % num_cores;
        int cur_gid = 0;
        for (int c = 0; c < num_cores; c++) {
            args[c].core_id = c;
            args[c].num_cores = num_cores;
            args[c].num_groups_local = base_g + (c < rem_g ? 1 : 0);
            args[c].first_gid = cur_gid;
            cur_gid += args[c].num_groups_local;
            args[c].dir = dir;
            args[c].rec_size = rec_size;
            args[c].warmup_sec = warmup_sec;
            args[c].run_sec = run_sec;
            args[c].max_bytes_per_core = (max_total_mb * 1024ULL * 1024ULL) / (uint64_t)num_cores;
            args[c].shared_per_core_wal = shared_per_core;
            args[c].use_datasync = use_datasync;
            args[c].use_direct = use_direct;
            pthread_create(&tids[c], NULL, uring_core_worker, &args[c]);
        }
        double sum_el = 0;
        for (int c = 0; c < num_cores; c++) {
            pthread_join(tids[c], NULL);
            total_commits += args[c].commits;
            total_errors += args[c].errors;
            sum_el += args[c].elapsed_s;
            all_n += args[c].n_lats;
        }
        wall_meas = sum_el / (double)num_cores;
        all_lats = malloc((all_n ? all_n : 1) * sizeof(uint64_t));
        size_t pos = 0;
        for (int c = 0; c < num_cores; c++) {
            memcpy(all_lats + pos, args[c].lats, args[c].n_lats * sizeof(uint64_t));
            pos += args[c].n_lats;
            free(args[c].lats);
        }
        free(tids); free(args);
    } else {
        pthread_t *tids = calloc((size_t)num_groups, sizeof(pthread_t));
        struct pthr_group_arg *args = calloc((size_t)num_groups, sizeof(*args));
        int shared_fd = -1;
        uint64_t shared_off = 0;
        if (shared_per_core) {
            char path[256];
            snprintf(path, sizeof(path), "%s/raft_pt_shared.wal", dir);
            unlink(path);
            shared_fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0644);
        }
        for (int g = 0; g < num_groups; g++) {
            args[g].gid = (uint32_t)g;
            args[g].dir = dir;
            args[g].rec_size = rec_size;
            args[g].warmup_sec = warmup_sec;
            args[g].run_sec = run_sec;
            args[g].max_bytes = (max_total_mb * 1024ULL * 1024ULL) / (uint64_t)num_groups;
            args[g].use_datasync = use_datasync;
            args[g].use_direct = use_direct;
            args[g].shared_fd = shared_fd;
            args[g].shared_off_ptr = shared_per_core ? &shared_off : NULL;
            pthread_create(&tids[g], NULL, pthread_group_worker, &args[g]);
        }
        double sum_el = 0;
        for (int g = 0; g < num_groups; g++) {
            pthread_join(tids[g], NULL);
            total_commits += args[g].commits;
            total_errors += args[g].errors;
            sum_el += args[g].elapsed_s;
            all_n += args[g].n_lats;
        }
        wall_meas = sum_el / (double)num_groups;
        if (shared_fd >= 0) close(shared_fd);
        all_lats = malloc((all_n ? all_n : 1) * sizeof(uint64_t));
        size_t pos = 0;
        for (int g = 0; g < num_groups; g++) {
            memcpy(all_lats + pos, args[g].lats, args[g].n_lats * sizeof(uint64_t));
            pos += args[g].n_lats;
            free(args[g].lats);
        }
        free(tids); free(args);
    }

    uint64_t wall1 = now_ns();
    read_proc_stat(&st1);
    getrusage(RUSAGE_SELF, &ru1);

    double qps = (wall_meas > 0) ? ((double)total_commits / wall_meas) : 0.0;
    double qps_per_core = qps / (double)num_cores;
    double tot_wall = (double)(wall1 - wall0) / 1e9;

    double dt_jiff = (double)(st1.total_jiffies - st0.total_jiffies);
    double busy_jiff = dt_jiff - (double)(st1.idle_jiffies - st0.idle_jiffies);
    double cpu_util_pct = dt_jiff > 0 ? (100.0 * busy_jiff / dt_jiff) : 0.0;
    double steal_pct = dt_jiff > 0 ? (100.0 * (double)(st1.steal_jiffies - st0.steal_jiffies) / dt_jiff) : 0.0;
    double ctxt_per_op = total_commits > 0 ? ((double)(st1.ctxt - st0.ctxt) / (double)total_commits) : 0.0;
    int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    double total_us_op = (total_commits > 0) ? ((cpu_util_pct / 100.0) * ncpu * tot_wall * 1e6 / (double)total_commits) : 0.0;

    qsort(all_lats, all_n, sizeof(uint64_t), cmp_u64);
    double p50 = all_n ? (double)all_lats[(size_t)(all_n * 0.50)] / 1e3 : 0.0;
    double p99 = all_n ? (double)all_lats[(size_t)(all_n * 0.99)] / 1e3 : 0.0;
    double p999 = all_n ? (double)all_lats[(size_t)(all_n * 0.999)] / 1e3 : 0.0;
    free(all_lats);

    printf("RAFT_WAL backend=%s layout=%s cores=%d groups=%d rec_B=%zu commits=%llu elapsed_s=%.3f "
           "qps=%.1f qps_per_core=%.1f p50_us=%.1f p99_us=%.1f p999_us=%.1f "
           "cpu_util_pct=%.1f cpu_us_op=%.2f ctxt_per_op=%.2f steal_pct=%.2f errors=%llu\n",
           backend, shared_per_core ? "shared_per_core" : "per_group",
           num_cores, num_groups, rec_size,
           (unsigned long long)total_commits, wall_meas,
           qps, qps_per_core, p50, p99, p999,
           cpu_util_pct, total_us_op, ctxt_per_op, steal_pct,
           (unsigned long long)total_errors);
    return total_errors ? 1 : 0;
}
