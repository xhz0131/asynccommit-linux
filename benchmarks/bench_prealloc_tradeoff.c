#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <liburing.h>

/*
 * bench_prealloc_tradeoff.c - Stage E3 Adaptive vs Fixed Preallocation Trade-off
 *
 * Workload:
 *   Part 1: 5,000 short-lived small files (1..4 x 4KiB = 4..16 KiB each) written
 *           via io_uring O_DIRECT RWF_DSYNC. Measures BOTH:
 *             - peak/open space amplification (before close)
 *             - post-close space amplification (after close() trim)
 *   Part 2: 16 long-lived WAL files appended concurrently (C=64) via io_uring
 *           O_DIRECT RWF_DSYNC for 3 seconds. Measures:
 *             - sustained WAL append throughput (commits/s)
 *             - post-close WAL space amplification
 */

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

int main(int argc, char **argv) {
    const char *dir = "/mnt/nvme_test";
    int n_small = 2000;
    int n_wal = 16;
    int wal_sec = 3;

    int opt;
    while ((opt = getopt(argc, argv, "d:s:w:t:")) != -1) {
        switch (opt) {
        case 'd': dir = optarg; break;
        case 's': n_small = atoi(optarg); break;
        case 'w': n_wal = atoi(optarg); break;
        case 't': wal_sec = atoi(optarg); break;
        default:
            fprintf(stderr, "Usage: %s -d <dir> [-s n_small] [-w n_wal] [-t wal_sec]\n", argv[0]);
            return 1;
        }
    }

    struct io_uring ring;
    if (io_uring_queue_init(256, &ring, 0) != 0) {
        perror("io_uring_queue_init");
        return 1;
    }

    void *buf = NULL;
    if (posix_memalign(&buf, 4096, 4096) != 0) {
        perror("posix_memalign");
        return 1;
    }
    memset(buf, 0x42, 4096);

    /* Part 1: Short-lived small files (4..16 KiB each), batched open to measure live space amp */
    uint64_t small_logical_bytes = 0;
    uint64_t small_open_disk_bytes = 0;
    uint64_t small_closed_disk_bytes = 0;

    char path[512];
    for (int i = 0; i < n_small; i++) {
        snprintf(path, sizeof(path), "%s/small_%05d.dat", dir, i);
        int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0644);
        if (fd < 0) { perror("open small"); return 1; }
        int nblks = 1 + (i % 4); /* 1..4 blocks = 4..16 KiB */
        for (int b = 0; b < nblks; b++) {
            struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
            io_uring_prep_write(sqe, fd, buf, 4096, (uint64_t)b * 4096ULL);
            sqe->rw_flags = RWF_DSYNC;
            io_uring_submit_and_wait(&ring, 1);
            struct io_uring_cqe *cqe;
            io_uring_wait_cqe(&ring, &cqe);
            if (cqe->res != 4096) {
                fprintf(stderr, "small write err=%d\n", cqe->res);
                io_uring_cqe_seen(&ring, cqe);
                close(fd);
                return 1;
            }
            io_uring_cqe_seen(&ring, cqe);
        }
        struct stat st;
        fstat(fd, &st);
        small_logical_bytes += (uint64_t)st.st_size;
        small_open_disk_bytes += (uint64_t)st.st_blocks * 512ULL;
        close(fd);

        stat(path, &st);
        small_closed_disk_bytes += (uint64_t)st.st_blocks * 512ULL;
    }

    /* Part 2: 16 concurrent WAL files (4 slots per WAL = 64 in-flight) */
    int *wfds = calloc((size_t)n_wal, sizeof(int));
    uint64_t *woffs = calloc((size_t)n_wal, sizeof(uint64_t));
    for (int i = 0; i < n_wal; i++) {
        snprintf(path, sizeof(path), "%s/wal_%03d.dat", dir, i);
        wfds[i] = open(path, O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0644);
        if (wfds[i] < 0) { perror("open wal"); return 1; }
    }

    int conc = 64;
    int inflight = 0;
    for (int s = 0; s < conc; s++) {
        int wi = s % n_wal;
        struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
        io_uring_prep_write(sqe, wfds[wi], buf, 4096, woffs[wi]);
        sqe->rw_flags = RWF_DSYNC;
        sqe->user_data = (uint64_t)wi;
        woffs[wi] += 4096;
        inflight++;
    }
    io_uring_submit(&ring);

    uint64_t t_start = now_ns();
    uint64_t t_warmup = t_start + 500000000ULL;
    uint64_t t_end = t_warmup + (uint64_t)wal_sec * 1000000000ULL;
    uint64_t wal_ops = 0;
    int stopping = 0;
    uint64_t t_meas_start = 0;

    while (inflight > 0) {
        struct io_uring_cqe *cqe;
        int ret = io_uring_wait_cqe(&ring, &cqe);
        if (ret < 0) break;
        unsigned head, count = 0;
        uint64_t now = now_ns();
        if (now >= t_end) stopping = 1;
        io_uring_for_each_cqe(&ring, head, cqe) {
            count++;
            inflight--;
            int wi = (int)cqe->user_data;
            if (now >= t_warmup && !stopping) {
                if (t_meas_start == 0) t_meas_start = now;
                wal_ops++;
            }
            if (!stopping) {
                struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
                if (sqe) {
                    io_uring_prep_write(sqe, wfds[wi], buf, 4096, woffs[wi]);
                    sqe->rw_flags = RWF_DSYNC;
                    sqe->user_data = (uint64_t)wi;
                    woffs[wi] += 4096;
                    inflight++;
                }
            }
        }
        io_uring_cq_advance(&ring, count);
        if (!stopping) io_uring_submit(&ring);
    }
    uint64_t t_meas_end = now_ns();
    double el_s = (t_meas_start > 0 && t_meas_end > t_meas_start) ?
                  (double)(t_meas_end - t_meas_start) / 1e9 : (double)wal_sec;

    uint64_t wal_logical = 0, wal_open_disk = 0, wal_closed_disk = 0;
    for (int i = 0; i < n_wal; i++) {
        struct stat st;
        fstat(wfds[i], &st);
        wal_logical += (uint64_t)st.st_size;
        wal_open_disk += (uint64_t)st.st_blocks * 512ULL;
        close(wfds[i]);
        snprintf(path, sizeof(path), "%s/wal_%03d.dat", dir, i);
        stat(path, &st);
        wal_closed_disk += (uint64_t)st.st_blocks * 512ULL;
    }

    printf("PREALLOC_RESULT n_small=%d small_logical_kb=%.1f small_open_disk_kb=%.1f small_closed_disk_kb=%.1f "
           "small_open_amp=%.2f small_closed_amp=%.2f wal_ops_s=%.1f wal_logical_mb=%.1f wal_open_amp=%.2f wal_closed_amp=%.2f\n",
           n_small,
           (double)small_logical_bytes / 1024.0,
           (double)small_open_disk_bytes / 1024.0,
           (double)small_closed_disk_bytes / 1024.0,
           small_logical_bytes ? (double)small_open_disk_bytes / (double)small_logical_bytes : 1.0,
           small_logical_bytes ? (double)small_closed_disk_bytes / (double)small_logical_bytes : 1.0,
           el_s > 0 ? (double)wal_ops / el_s : 0.0,
           (double)wal_logical / (1024.0 * 1024.0),
           wal_logical ? (double)wal_open_disk / (double)wal_logical : 1.0,
           wal_logical ? (double)wal_closed_disk / (double)wal_logical : 1.0);

    free(wfds);
    free(woffs);
    free(buf);
    io_uring_queue_exit(&ring);
    return 0;
}
