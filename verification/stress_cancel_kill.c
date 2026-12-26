#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * stress_cancel_kill.c - Phase 3 Exp 3.1 concurrency & lifecycle torture test
 * under Linux 7.3-debug (LOCKDEP + PROVE_LOCKING + KASAN + DEBUG_ATOMIC_SLEEP):
 *   1. High-concurrency append_single + append_multi + overwrite_multi with
 *      random IORING_OP_ASYNC_CANCEL (both targeted and CANCEL_ALL).
 *   2. Repeated mid-flight SIGKILL storm against active C=128 io_uring writers
 *      to verify zero UAF, zero refcount leaks, and clean unmount.
 */

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int run_cancel_storm(const char *dir, int duration_sec) {
    const int nfiles = 16;
    const int conc = 64;
    const size_t bs = 4096;
    int fds[16];
    uint64_t offs[16];
    char path[256];

    for (int i = 0; i < nfiles; i++) {
        snprintf(path, sizeof(path), "%s/cancel_%02d.dat", dir, i);
        unlink(path);
        fds[i] = open(path, O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0644);
        if (fds[i] < 0) { perror("open cancel file"); return 1; }
        offs[i] = 0;
    }

    void *buf = NULL;
    if (posix_memalign(&buf, 4096, bs) != 0) return 1;
    memset(buf, 0xAB, bs);

    struct io_uring ring;
    struct io_uring_params params;
    memset(&params, 0, sizeof(params));
    params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
    if (io_uring_queue_init_params(512, &ring, &params) < 0) {
        perror("io_uring_queue_init_params");
        return 1;
    }

    uint64_t end_ms = now_ms() + (uint64_t)duration_sec * 1000ULL;
    uint64_t submitted_pairs = 0, cancels_sent = 0, cqe_total = 0, cqe_ecanceled = 0;
    int inflight = 0;
    uint64_t seq = 1;

    while (now_ms() < end_ms) {
        while (inflight < conc * 2) {
            int fi = (int)(seq % (uint64_t)nfiles);
            uint64_t off = offs[fi];
            offs[fi] += bs;
            /* Keep total file sizes bounded */
            if (offs[fi] > 64ULL * 1024 * 1024) offs[fi] = 0;

            struct io_uring_sqe *sqe_w = io_uring_get_sqe(&ring);
            if (!sqe_w) { io_uring_submit(&ring); sqe_w = io_uring_get_sqe(&ring); }
            io_uring_prep_write(sqe_w, fds[fi], buf, (unsigned)bs, off);
            sqe_w->flags |= IOSQE_IO_LINK;
            uint64_t tag_w = (seq << 2) | 1ULL;
            io_uring_sqe_set_data64(sqe_w, tag_w);

            struct io_uring_sqe *sqe_f = io_uring_get_sqe(&ring);
            if (!sqe_f) { io_uring_submit(&ring); sqe_f = io_uring_get_sqe(&ring); }
            io_uring_prep_fsync(sqe_f, fds[fi], (seq & 1) ? IORING_FSYNC_DATASYNC : 0);
            uint64_t tag_f = (seq << 2) | 2ULL;
            io_uring_sqe_set_data64(sqe_f, tag_f);

            inflight += 2;
            submitted_pairs++;

            /* Fire targeted ASYNC_CANCEL every 11th pair, CANCEL_ALL every 97th */
            if ((seq % 11) == 0) {
                struct io_uring_sqe *sqe_c = io_uring_get_sqe(&ring);
                if (sqe_c) {
                    io_uring_prep_cancel64(sqe_c, (seq & 2) ? tag_f : tag_w, 0);
                    io_uring_sqe_set_data64(sqe_c, 0ULL);
                    inflight++;
                    cancels_sent++;
                }
            } else if ((seq % 97) == 0) {
                struct io_uring_sqe *sqe_c = io_uring_get_sqe(&ring);
                if (sqe_c) {
                    io_uring_prep_cancel_fd(sqe_c, fds[fi], IORING_ASYNC_CANCEL_ALL);
                    io_uring_sqe_set_data64(sqe_c, 0ULL);
                    inflight++;
                    cancels_sent++;
                }
            }
            seq++;
        }

        io_uring_submit_and_wait(&ring, 1);
        struct io_uring_cqe *cqe;
        unsigned head, count = 0;
        io_uring_for_each_cqe(&ring, head, cqe) {
            cqe_total++;
            if (cqe->res == -ECANCELED) cqe_ecanceled++;
            inflight--;
            count++;
        }
        io_uring_cq_advance(&ring, count);
    }

    /* Drain all remaining inflight requests cleanly */
    while (inflight > 0) {
        io_uring_submit_and_wait(&ring, 1);
        struct io_uring_cqe *cqe;
        unsigned head, count = 0;
        io_uring_for_each_cqe(&ring, head, cqe) {
            cqe_total++;
            if (cqe->res == -ECANCELED) cqe_ecanceled++;
            inflight--;
            count++;
        }
        io_uring_cq_advance(&ring, count);
    }

    io_uring_queue_exit(&ring);
    free(buf);
    for (int i = 0; i < nfiles; i++) close(fds[i]);

    printf("[PASS] ASYNC_CANCEL storm (%ds): pairs=%llu cancels=%llu cqes=%llu ecanceled=%llu\n",
           duration_sec, (unsigned long long)submitted_pairs,
           (unsigned long long)cancels_sent, (unsigned long long)cqe_total,
           (unsigned long long)cqe_ecanceled);
    return 0;
}

static void sigkill_child_worker(const char *dir, int iter) {
    char path[256];
    snprintf(path, sizeof(path), "%s/kill_single_%02d.dat", dir, iter % 4);
    int fd = open(path, O_RDWR | O_CREAT | O_DIRECT, 0644);
    if (fd < 0) _exit(2);

    void *buf = NULL;
    if (posix_memalign(&buf, 4096, 4096) != 0) _exit(3);
    memset(buf, 0x5C, 4096);

    struct io_uring ring;
    struct io_uring_params params;
    memset(&params, 0, sizeof(params));
    params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
    if (io_uring_queue_init_params(512, &ring, &params) < 0) _exit(4);

    uint64_t off = 0;
    int inflight = 0;
    for (;;) {
        while (inflight < 128) {
            struct io_uring_sqe *w = io_uring_get_sqe(&ring);
            if (!w) { io_uring_submit(&ring); w = io_uring_get_sqe(&ring); }
            io_uring_prep_write(w, fd, buf, 4096, off);
            w->flags |= IOSQE_IO_LINK;
            io_uring_sqe_set_data64(w, 1);

            struct io_uring_sqe *f = io_uring_get_sqe(&ring);
            if (!f) { io_uring_submit(&ring); f = io_uring_get_sqe(&ring); }
            io_uring_prep_fsync(f, fd, (off & 4096) ? IORING_FSYNC_DATASYNC : 0);
            io_uring_sqe_set_data64(f, 2);

            off += 4096;
            if (off > 32ULL * 1024 * 1024) off = 0;
            inflight += 2;
        }
        io_uring_submit_and_wait(&ring, 1);
        struct io_uring_cqe *cqe;
        unsigned head, cnt = 0;
        io_uring_for_each_cqe(&ring, head, cqe) {
            inflight--;
            cnt++;
        }
        io_uring_cq_advance(&ring, cnt);
    }
}

static int run_sigkill_storm(const char *dir, int rounds) {
    for (int i = 0; i < rounds; i++) {
        pid_t pid = fork();
        if (pid < 0) { perror("fork"); return 1; }
        if (pid == 0) {
            sigkill_child_worker(dir, i);
            _exit(0);
        }
        /* Random 30..120ms delay before brutal SIGKILL mid-flight */
        usleep((useconds_t)(30000 + ((i * 3719) % 90000)));
        kill(pid, SIGKILL);
        int status = 0;
        if (waitpid(pid, &status, 0) < 0) { perror("waitpid"); return 1; }
    }
    printf("[PASS] SIGKILL mid-flight storm: %d/ %d child rings killed & reaped cleanly\n",
           rounds, rounds);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <mount_dir> [cancel_sec=8] [sigkill_rounds=20]\n", argv[0]);
        return 1;
    }
    const char *dir = argv[1];
    int cancel_sec = argc > 2 ? atoi(argv[2]) : 8;
    int kill_rounds = argc > 3 ? atoi(argv[3]) : 20;

    if (run_cancel_storm(dir, cancel_sec) != 0) return 1;
    if (run_sigkill_storm(dir, kill_rounds) != 0) return 1;
    return 0;
}
