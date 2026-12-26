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
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/uio.h>

#define MAX_SAMPLES_TOTAL 2000000

enum pt_mode {
    PT_APPEND_MULTI = 0,
    PT_APPEND_SINGLE,
    PT_OVERWRITE_MULTI,
    PT_GROUP_COMMIT_SINGLE
};

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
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
    printf("%s_avg_us=%.2f %s_p50_us=%.2f %s_p90_us=%.2f %s_p99_us=%.2f %s_p999_us=%.2f %s_max_us=%.2f\n",
           prefix, (sum / n) / 1000.0,
           prefix, pct(arr, n, 50.0) / 1000.0,
           prefix, pct(arr, n, 90.0) / 1000.0,
           prefix, pct(arr, n, 99.0) / 1000.0,
           prefix, pct(arr, n, 99.9) / 1000.0,
           prefix, arr[n - 1] / 1000.0);
}

struct gc_req {
    void *buf;
    size_t len;
    int err;
    bool done;
    struct gc_req *next;
};

struct shared_state {
    enum pt_mode mode;
    int conc;
    size_t bs;
    bool use_direct;
    bool use_datasync;
    int shared_fd;
    uint64_t prealloc_multi;
    uint64_t max_bytes;
    _Atomic uint64_t global_off;
    _Atomic uint64_t total_bytes;
    _Atomic bool measuring;
    _Atomic bool stopping;
    uint64_t t_meas_start;

    /* Group commit state */
    pthread_mutex_t gc_mu;
    pthread_cond_t gc_cv_leader;
    pthread_cond_t gc_cv_done;
    struct gc_req *gc_head;
    struct gc_req *gc_tail;
    uint64_t gc_batches;
    uint64_t gc_items;
};

struct worker_arg {
    int id;
    int fd;
    void *buf;
    struct shared_state *st;
    uint64_t commits;
    uint64_t write_err;
    uint64_t fsync_err;
    uint64_t *tot_lats;
    uint64_t *wr_lats;
    uint64_t *fs_lats;
    size_t cap;
    size_t n_tot, n_wr, n_fs;
    uint64_t seen_tot, seen_wr, seen_fs;
    uint64_t rng;
};

static inline uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

static inline void rec(uint64_t *arr, size_t cap, size_t *n, uint64_t *seen, uint64_t *rng, uint64_t val) {
    uint64_t k = (*seen)++;
    if (k < cap) {
        arr[k] = val;
        *n = (size_t)(k + 1);
    } else {
        uint64_t idx = xorshift64(rng) % (k + 1);
        if (idx < cap) arr[idx] = val;
    }
}

static void *gc_leader_fn(void *arg) {
    struct shared_state *st = (struct shared_state *)arg;
    struct iovec *iovs = calloc((size_t)st->conc, sizeof(*iovs));
    if (!iovs) { perror("calloc iovs"); return NULL; }

    while (1) {
        pthread_mutex_lock(&st->gc_mu);
        while (!st->gc_head && !atomic_load_explicit(&st->stopping, memory_order_acquire)) {
            pthread_cond_wait(&st->gc_cv_leader, &st->gc_mu);
        }
        struct gc_req *batch = st->gc_head;
        st->gc_head = st->gc_tail = NULL;
        pthread_mutex_unlock(&st->gc_mu);

        if (!batch) {
            if (atomic_load_explicit(&st->stopping, memory_order_acquire)) break;
            continue;
        }

        int cnt = 0;
        size_t total_len = 0;
        for (struct gc_req *r = batch; r; r = r->next) {
            iovs[cnt].iov_base = r->buf;
            iovs[cnt].iov_len = r->len;
            total_len += r->len;
            cnt++;
        }

        uint64_t off = atomic_fetch_add_explicit(&st->global_off, total_len, memory_order_relaxed);
        ssize_t w = pwritev(st->shared_fd, iovs, cnt, (off_t)off);
        int err = 0;
        if (w != (ssize_t)total_len) {
            err = (w < 0) ? -errno : -EIO;
        } else {
            int fr = st->use_datasync ? fdatasync(st->shared_fd) : fsync(st->shared_fd);
            if (fr < 0) err = -errno;
        }
        atomic_fetch_add_explicit(&st->total_bytes, total_len, memory_order_relaxed);

        pthread_mutex_lock(&st->gc_mu);
        if (atomic_load_explicit(&st->measuring, memory_order_relaxed) &&
            !atomic_load_explicit(&st->stopping, memory_order_relaxed)) {
            st->gc_batches++;
            st->gc_items += (uint64_t)cnt;
        }
        for (struct gc_req *r = batch; r; r = r->next) {
            r->err = err;
            r->done = true;
        }
        pthread_cond_broadcast(&st->gc_cv_done);
        pthread_mutex_unlock(&st->gc_mu);
    }

    free(iovs);
    return NULL;
}

static void *worker_fn(void *arg) {
    struct worker_arg *w = (struct worker_arg *)arg;
    struct shared_state *st = w->st;
    uint64_t local_off = 0;

    while (!atomic_load_explicit(&st->stopping, memory_order_acquire)) {
        uint64_t t0 = now_ns();
        if (st->mode == PT_GROUP_COMMIT_SINGLE) {
            struct gc_req req = { .buf = w->buf, .len = st->bs, .err = 0, .done = false, .next = NULL };
            pthread_mutex_lock(&st->gc_mu);
            if (atomic_load_explicit(&st->stopping, memory_order_acquire)) {
                pthread_mutex_unlock(&st->gc_mu);
                break;
            }
            if (!st->gc_head) {
                st->gc_head = st->gc_tail = &req;
                pthread_cond_signal(&st->gc_cv_leader);
            } else {
                st->gc_tail->next = &req;
                st->gc_tail = &req;
            }
            while (!req.done) {
                pthread_cond_wait(&st->gc_cv_done, &st->gc_mu);
            }
            pthread_mutex_unlock(&st->gc_mu);
            uint64_t t2 = now_ns();
            if (req.err < 0) w->fsync_err++;
            if (atomic_load_explicit(&st->measuring, memory_order_relaxed) &&
                !atomic_load_explicit(&st->stopping, memory_order_relaxed)) {
                w->commits++;
                if (t0 >= st->t_meas_start) {
                    rec(w->tot_lats, w->cap, &w->n_tot, &w->seen_tot, &w->rng, t2 - t0);
                }
            }
            continue;
        }

        uint64_t off = 0;
        if (st->mode == PT_APPEND_SINGLE) {
            off = atomic_fetch_add_explicit(&st->global_off, st->bs, memory_order_relaxed);
        } else if (st->mode == PT_APPEND_MULTI) {
            off = local_off;
            local_off += st->bs;
        } else if (st->mode == PT_OVERWRITE_MULTI) {
            off = local_off;
            local_off = (local_off + st->bs) % st->prealloc_multi;
        }

        ssize_t wr = pwrite(w->fd, w->buf, st->bs, (off_t)off);
        uint64_t t1 = now_ns();
        if (wr != (ssize_t)st->bs) w->write_err++;

        int fr = st->use_datasync ? fdatasync(w->fd) : fsync(w->fd);
        uint64_t t2 = now_ns();
        if (fr < 0) w->fsync_err++;

        atomic_fetch_add_explicit(&st->total_bytes, st->bs, memory_order_relaxed);

        if (atomic_load_explicit(&st->measuring, memory_order_relaxed) &&
            !atomic_load_explicit(&st->stopping, memory_order_relaxed)) {
            w->commits++;
            if (t0 >= st->t_meas_start) {
                rec(w->tot_lats, w->cap, &w->n_tot, &w->seen_tot, &w->rng, t2 - t0);
                rec(w->wr_lats,  w->cap, &w->n_wr,  &w->seen_wr,  &w->rng, t1 - t0);
                rec(w->fs_lats,  w->cap, &w->n_fs,  &w->seen_fs,  &w->rng, t2 - t1);
            }
        }
    }
    return NULL;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s -d <dir> -m <mode> [-c threads] [-t sec] [-W warmup] [-b bs] [-o O_DIRECT] [-f datasync] [-F max_mb]\n"
            "Modes: append_multi, append_single, overwrite_multi, group_commit_single\n",
            prog);
    exit(1);
}

int main(int argc, char **argv) {
    const char *dir = "/mnt/test";
    const char *mode_str = "append_multi";
    int conc = 16;
    int run_sec = 5;
    int warmup_sec = 1;
    size_t bs = 4096;
    bool use_direct = false;
    bool use_datasync = false;
    uint64_t max_total_mb = 3000;

    int opt;
    while ((opt = getopt(argc, argv, "d:m:c:t:W:b:ofF:")) != -1) {
        switch (opt) {
        case 'd': dir = optarg; break;
        case 'm': mode_str = optarg; break;
        case 'c': conc = atoi(optarg); break;
        case 't': run_sec = atoi(optarg); break;
        case 'W': warmup_sec = atoi(optarg); break;
        case 'b': bs = (size_t)atoi(optarg); break;
        case 'o': use_direct = true; break;
        case 'f': use_datasync = true; break;
        case 'F': max_total_mb = (uint64_t)atoll(optarg); break;
        default: usage(argv[0]);
        }
    }

    struct shared_state st;
    memset(&st, 0, sizeof(st));
    if (strcmp(mode_str, "append_multi") == 0) st.mode = PT_APPEND_MULTI;
    else if (strcmp(mode_str, "append_single") == 0) st.mode = PT_APPEND_SINGLE;
    else if (strcmp(mode_str, "overwrite_multi") == 0) st.mode = PT_OVERWRITE_MULTI;
    else if (strcmp(mode_str, "group_commit_single") == 0) st.mode = PT_GROUP_COMMIT_SINGLE;
    else usage(argv[0]);

    if (conc < 1 || conc > 1024) {
        fprintf(stderr, "Invalid thread count %d\n", conc);
        return 1;
    }

    st.conc = conc;
    st.bs = bs;
    st.use_direct = use_direct;
    st.use_datasync = use_datasync;
    st.prealloc_multi = 1024ULL * 1024;
    st.max_bytes = (max_total_mb > 0) ? (max_total_mb * 1024ULL * 1024ULL) : UINT64_MAX;
    pthread_mutex_init(&st.gc_mu, NULL);
    pthread_cond_init(&st.gc_cv_leader, NULL);
    pthread_cond_init(&st.gc_cv_done, NULL);

    bool is_single = (st.mode == PT_APPEND_SINGLE || st.mode == PT_GROUP_COMMIT_SINGLE);
    bool is_overwrite = (st.mode == PT_OVERWRITE_MULTI);

    char *init_buf = NULL;
    if (posix_memalign((void **)&init_buf, 4096, 1024 * 1024) != 0) {
        perror("posix_memalign init");
        return 1;
    }
    memset(init_buf, 0x5a, 1024 * 1024);

    struct worker_arg *workers = calloc((size_t)conc, sizeof(*workers));
    pthread_t *tids = calloc((size_t)conc, sizeof(*tids));
    if (!workers || !tids) { perror("calloc"); return 1; }

    size_t per_cap = MAX_SAMPLES_TOTAL / (size_t)conc;
    if (per_cap < 4096) per_cap = 4096;

    if (is_single) {
        char path[512];
        snprintf(path, sizeof(path), "%s/bench_pt_single.dat", dir);
        unlink(path);
        int flags = O_RDWR | O_CREAT | O_TRUNC;
        if (use_direct) flags |= O_DIRECT;
        st.shared_fd = open(path, flags, 0644);
        if (st.shared_fd < 0) { perror("open single"); return 1; }
    }

    for (int i = 0; i < conc; i++) {
        workers[i].id = i;
        workers[i].st = &st;
        workers[i].cap = per_cap;
        workers[i].rng = 0x9e3779b97f4a7c15ULL ^ ((uint64_t)(i + 1) * 0xbf58476d1ce4e5b9ULL);
        workers[i].tot_lats = malloc(per_cap * sizeof(uint64_t));
        workers[i].wr_lats  = malloc(per_cap * sizeof(uint64_t));
        workers[i].fs_lats  = malloc(per_cap * sizeof(uint64_t));
        if (posix_memalign(&workers[i].buf, 4096, bs) != 0) { perror("memalign"); return 1; }
        memset(workers[i].buf, (char)(0x30 + (i & 0x3f)), bs);

        if (is_single) {
            workers[i].fd = st.shared_fd;
        } else {
            char path[512];
            snprintf(path, sizeof(path), "%s/bench_pt_%04d.dat", dir, i);
            unlink(path);
            int flags = O_RDWR | O_CREAT | O_TRUNC;
            if (use_direct) flags |= O_DIRECT;
            workers[i].fd = open(path, flags, 0644);
            if (workers[i].fd < 0) { perror("open multi"); return 1; }
            if (is_overwrite) {
                if (pwrite(workers[i].fd, init_buf, st.prealloc_multi, 0) != (ssize_t)st.prealloc_multi) {
                    perror("pwrite prealloc"); return 1;
                }
                fsync(workers[i].fd);
            }
        }
    }
    free(init_buf);

    pthread_t leader_tid;
    if (st.mode == PT_GROUP_COMMIT_SINGLE) {
        pthread_create(&leader_tid, NULL, gc_leader_fn, &st);
    }
    for (int i = 0; i < conc; i++) {
        pthread_create(&tids[i], NULL, worker_fn, &workers[i]);
    }

    if (warmup_sec > 0) sleep((unsigned)warmup_sec);

    struct proc_stat_snap st_start, st_end;
    struct rusage ru_start, ru_end;
    st.t_meas_start = now_ns();
    read_proc_stat(&st_start);
    getrusage(RUSAGE_SELF, &ru_start);
    atomic_store_explicit(&st.measuring, true, memory_order_release);

    uint64_t t_end_target = st.t_meas_start + (uint64_t)run_sec * 1000000000ULL;
    while (now_ns() < t_end_target) {
        if (!is_overwrite && atomic_load_explicit(&st.total_bytes, memory_order_relaxed) >= st.max_bytes) {
            break;
        }
        usleep(10000);
    }

    uint64_t t_meas_end = now_ns();
    read_proc_stat(&st_end);
    getrusage(RUSAGE_SELF, &ru_end);
    if (st.mode == PT_GROUP_COMMIT_SINGLE) {
        pthread_mutex_lock(&st.gc_mu);
        atomic_store_explicit(&st.stopping, true, memory_order_release);
        pthread_cond_signal(&st.gc_cv_leader);
        pthread_mutex_unlock(&st.gc_mu);
    } else {
        atomic_store_explicit(&st.stopping, true, memory_order_release);
    }

    for (int i = 0; i < conc; i++) pthread_join(tids[i], NULL);
    if (st.mode == PT_GROUP_COMMIT_SINGLE) pthread_join(leader_tid, NULL);

    uint64_t completed = 0, werr = 0, ferr = 0;
    size_t tot_n = 0, wr_n = 0, fs_n = 0;
    for (int i = 0; i < conc; i++) {
        completed += workers[i].commits;
        werr += workers[i].write_err;
        ferr += workers[i].fsync_err;
        tot_n += workers[i].n_tot;
        wr_n  += workers[i].n_wr;
        fs_n  += workers[i].n_fs;
    }

    uint64_t *all_tot = malloc((tot_n ? tot_n : 1) * sizeof(uint64_t));
    uint64_t *all_wr  = malloc((wr_n ? wr_n : 1) * sizeof(uint64_t));
    uint64_t *all_fs  = malloc((fs_n ? fs_n : 1) * sizeof(uint64_t));
    size_t ot = 0, ow = 0, of = 0;
    for (int i = 0; i < conc; i++) {
        memcpy(all_tot + ot, workers[i].tot_lats, workers[i].n_tot * sizeof(uint64_t)); ot += workers[i].n_tot;
        memcpy(all_wr  + ow, workers[i].wr_lats,  workers[i].n_wr  * sizeof(uint64_t)); ow += workers[i].n_wr;
        memcpy(all_fs  + of, workers[i].fs_lats,  workers[i].n_fs  * sizeof(uint64_t)); of += workers[i].n_fs;
    }

    double elapsed_s = (double)(t_meas_end - st.t_meas_start) / 1e9;
    double throughput = (elapsed_s > 0) ? ((double)completed / elapsed_s) : 0.0;

    long clk_tck = sysconf(_SC_CLK_TCK);
    uint64_t d_busy = (st_end.user - st_start.user) + (st_end.nice - st_start.nice) +
                      (st_end.sys  - st_start.sys)  + (st_end.irq  - st_start.irq) +
                      (st_end.softirq - st_start.softirq);
    uint64_t d_steal = st_end.steal - st_start.steal;
    uint64_t d_all = d_busy + (st_end.idle - st_start.idle) + (st_end.iowait - st_start.iowait) + d_steal;
    double sys_cpu_us = ((double)d_busy / (double)clk_tck) * 1e6;
    double cpu_util_pct = d_all ? (100.0 * (double)d_busy / (double)d_all) : 0.0;
    double steal_pct = d_all ? (100.0 * (double)d_steal / (double)d_all) : 0.0;

    double proc_cpu_us = (double)(ru_end.ru_utime.tv_sec - ru_start.ru_utime.tv_sec) * 1e6 +
                         (double)(ru_end.ru_utime.tv_usec - ru_start.ru_utime.tv_usec) +
                         (double)(ru_end.ru_stime.tv_sec - ru_start.ru_stime.tv_sec) * 1e6 +
                         (double)(ru_end.ru_stime.tv_usec - ru_start.ru_stime.tv_usec);
    double total_cpu_us = (sys_cpu_us > proc_cpu_us) ? sys_cpu_us : proc_cpu_us;
    uint64_t d_ctxt = st_end.ctxt - st_start.ctxt;

    int total_threads = conc + 1 + (st.mode == PT_GROUP_COMMIT_SINGLE ? 1 : 0);
    double avg_batch = (st.gc_batches > 0) ? ((double)st.gc_items / (double)st.gc_batches) : 1.0;

    printf("RESULT engine=pthreads mode=%s conc=%d direct=%d datasync=%d threads=%d elapsed_s=%.3f commits=%lu throughput_ops=%.1f avg_batch=%.2f write_err=%lu fsync_err=%lu\n",
           mode_str, conc, use_direct, use_datasync, total_threads, elapsed_s,
           completed, throughput, avg_batch, werr, ferr);
    printf("CPU total_cpu_util_pct=%.1f steal_pct=%.2f total_us_op=%.2f proc_us_op=%.2f ctxt_per_op=%.2f ctxt_per_sec=%.0f\n",
           cpu_util_pct, steal_pct,
           completed ? total_cpu_us / completed : 0.0,
           completed ? proc_cpu_us / completed : 0.0,
           completed ? (double)d_ctxt / completed : 0.0,
           elapsed_s > 0 ? (double)d_ctxt / elapsed_s : 0.0);

    print_lat_stats("TOTAL", all_tot, tot_n);
    if (st.mode != PT_GROUP_COMMIT_SINGLE) {
        print_lat_stats("WRITE", all_wr, wr_n);
        print_lat_stats("FSYNC", all_fs, fs_n);
    }

    free(all_tot); free(all_wr); free(all_fs);
    if (is_single) close(st.shared_fd);
    for (int i = 0; i < conc; i++) {
        if (!is_single) close(workers[i].fd);
        free(workers[i].buf);
        free(workers[i].tot_lats);
        free(workers[i].wr_lats);
        free(workers[i].fs_lats);
    }
    free(workers);
    free(tids);
    return 0;
}
