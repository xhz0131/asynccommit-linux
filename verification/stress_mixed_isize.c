#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif

/*
 * stress_mixed_isize.c - High-Intensity Multi-Core Race Torture for M2.1 i_size Safety
 *
 * Concurrently hammers the EXACT SAME inode with:
 *   - 2 io_uring threads issuing non-blocking O_DIRECT extending appends + FSYNC & RWF_DSYNC
 *   - 1 Buffered Write thread issuing unaligned/block extending pwrite()s
 *   - 1 Shared mmap() writer dirtying mapped pages concurrently + msync(MS_ASYNC)
 *   - 1 Truncate / Punch-Hole / Fallocate(KEEP_SIZE) mutator thread
 *   - 1 Reader / fstat() auditor verifying i_size_seqcount never livelocks or tears
 *
 * Must pass under LOCKDEP + KASAN + DEBUG_ATOMIC_SLEEP (+ KCSAN) with 0 dmesg warnings
 * and 0 e2fsck errors!
 */

struct torture_ctx {
    char path[512];
    _Atomic bool stop;
    _Atomic uint64_t next_off;
    _Atomic uint64_t async_dio_ops;
    _Atomic uint64_t dsync_ops;
    _Atomic uint64_t buf_ops;
    _Atomic uint64_t mmap_ops;
    _Atomic uint64_t trunc_ops;
    _Atomic uint64_t stat_ops;
    _Atomic uint64_t fatal_errs;
};

#define MAX_FILE_BYTES (64ULL * 1024 * 1024)

static void *uring_dio_extender(void *arg) {
    struct torture_ctx *ctx = (struct torture_ctx *)arg;
    int fd = open(ctx->path, O_RDWR | O_DIRECT);
    if (fd < 0) { perror("open dio"); atomic_fetch_add(&ctx->fatal_errs, 1); return NULL; }

    struct io_uring ring;
    if (io_uring_queue_init(128, &ring, 0) < 0) {
        perror("io_uring_queue_init");
        close(fd);
        atomic_fetch_add(&ctx->fatal_errs, 1);
        return NULL;
    }

    void *bufs[32];
    for (int i = 0; i < 32; i++) {
        if (posix_memalign(&bufs[i], 4096, 4096) != 0) abort();
        memset(bufs[i], 0xA0 + i, 4096);
    }

    uint64_t iter = 0;
    while (!atomic_load_explicit(&ctx->stop, memory_order_relaxed)) {
        int batch = 16;
        int expected_cqes = 0;
        for (int i = 0; i < batch; i++) {
            uint64_t off = atomic_fetch_add_explicit(&ctx->next_off, 4096, memory_order_relaxed);
            if (off >= MAX_FILE_BYTES) {
                atomic_store_explicit(&ctx->next_off, 65536, memory_order_relaxed);
                off = 65536 + (uint64_t)i * 4096;
            }
            bool use_single_sqe_dsync = ((iter + (uint64_t)i) % 2 == 0);
            struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
            io_uring_prep_write(sqe, fd, bufs[i], 4096, off);
            if (use_single_sqe_dsync) {
                sqe->rw_flags |= RWF_DSYNC;
                io_uring_sqe_set_data64(sqe, 2);
                expected_cqes += 1;
            } else {
                sqe->flags |= IOSQE_IO_LINK;
                io_uring_sqe_set_data64(sqe, 1);
                struct io_uring_sqe *fsqe = io_uring_get_sqe(&ring);
                io_uring_prep_fsync(fsqe, fd, IORING_FSYNC_DATASYNC);
                io_uring_sqe_set_data64(fsqe, 1);
                expected_cqes += 2;
            }
        }
        io_uring_submit(&ring);

        int reaped = 0;
        while (reaped < expected_cqes) {
            struct io_uring_cqe *cqe;
            int r = io_uring_wait_cqe(&ring, &cqe);
            if (r < 0) {
                if (r == -EINTR) continue;
                break;
            }
            uint64_t tag = io_uring_cqe_get_data64(cqe);
            if (cqe->res < 0 && cqe->res != -ECANCELED && cqe->res != -ENOSPC) {
                fprintf(stderr, "Unexpected CQE err=%d\n", cqe->res);
                atomic_fetch_add(&ctx->fatal_errs, 1);
            }
            if (tag == 2) atomic_fetch_add(&ctx->dsync_ops, 1);
            else atomic_fetch_add(&ctx->async_dio_ops, 1);
            io_uring_cqe_seen(&ring, cqe);
            reaped++;
        }
        iter++;
    }

    io_uring_queue_exit(&ring);
    for (int i = 0; i < 32; i++) free(bufs[i]);
    close(fd);
    return NULL;
}

static void *buffered_extender(void *arg) {
    struct torture_ctx *ctx = (struct torture_ctx *)arg;
    int fd = open(ctx->path, O_RDWR);
    if (fd < 0) { perror("open buffered"); atomic_fetch_add(&ctx->fatal_errs, 1); return NULL; }

    char buf[5120];
    memset(buf, 0x5B, sizeof(buf));

    while (!atomic_load_explicit(&ctx->stop, memory_order_relaxed)) {
        /* Deliberately write unaligned buffered extensions racing against 4K DIO extends */
        uint64_t off = atomic_fetch_add_explicit(&ctx->next_off, 4096, memory_order_relaxed);
        if (off >= MAX_FILE_BYTES) off = 131072;
        ssize_t w = pwrite(fd, buf, 3333, (off_t)off);
        if (w < 0 && errno != ENOSPC) {
            perror("buffered pwrite");
            atomic_fetch_add(&ctx->fatal_errs, 1);
        }
        atomic_fetch_add(&ctx->buf_ops, 1);
        if ((atomic_load_explicit(&ctx->buf_ops, memory_order_relaxed) % 64) == 0) {
            fdatasync(fd);
        }
    }
    close(fd);
    return NULL;
}

static void *mmap_mutator(void *arg) {
    struct torture_ctx *ctx = (struct torture_ctx *)arg;
    int fd = open(ctx->path, O_RDWR);
    if (fd < 0) { perror("open mmap"); atomic_fetch_add(&ctx->fatal_errs, 1); return NULL; }

    size_t map_len = 65536;
    uint8_t *map = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        perror("mmap");
        close(fd);
        atomic_fetch_add(&ctx->fatal_errs, 1);
        return NULL;
    }

    uint8_t v = 1;
    while (!atomic_load_explicit(&ctx->stop, memory_order_relaxed)) {
        for (size_t off = 0; off < map_len; off += 4096) {
            map[off] = v++;
        }
        msync(map, map_len, MS_ASYNC);
        atomic_fetch_add(&ctx->mmap_ops, 1);
        usleep(500);
    }

    munmap(map, map_len);
    close(fd);
    return NULL;
}

static void *truncate_punch_racer(void *arg) {
    struct torture_ctx *ctx = (struct torture_ctx *)arg;
    int fd = open(ctx->path, O_RDWR);
    if (fd < 0) { perror("open trunc"); atomic_fetch_add(&ctx->fatal_errs, 1); return NULL; }

    while (!atomic_load_explicit(&ctx->stop, memory_order_relaxed)) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size > (off_t)(512 * 1024)) {
            fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 131072, 16384);
            off_t target = (st.st_size / 2) & ~4095LL;
            if (target < 65536) target = 65536;
            if (ftruncate(fd, target) == 0) {
                atomic_store_explicit(&ctx->next_off, (uint64_t)target, memory_order_relaxed);
                atomic_fetch_add(&ctx->trunc_ops, 1);
            }
        }
        usleep(10000);
    }
    close(fd);
    return NULL;
}

static void *stat_and_read_auditor(void *arg) {
    struct torture_ctx *ctx = (struct torture_ctx *)arg;
    int fd = open(ctx->path, O_RDONLY);
    if (fd < 0) { perror("open stat"); atomic_fetch_add(&ctx->fatal_errs, 1); return NULL; }

    char rbuf[4096];
    while (!atomic_load_explicit(&ctx->stop, memory_order_relaxed)) {
        struct stat st;
        if (fstat(fd, &st) != 0) {
            perror("fstat");
            atomic_fetch_add(&ctx->fatal_errs, 1);
            break;
        }
        if (st.st_size < 0 || (uint64_t)st.st_size > MAX_FILE_BYTES * 2) {
            fprintf(stderr, "TORN i_size detected: %lld\n", (long long)st.st_size);
            atomic_fetch_add(&ctx->fatal_errs, 1);
            break;
        }
        if (st.st_size >= 8192) {
            (void)pread(fd, rbuf, 4096, st.st_size - 4096);
        }
        atomic_fetch_add(&ctx->stat_ops, 1);
    }
    close(fd);
    return NULL;
}

int main(int argc, char **argv) {
    const char *dir = (argc > 1) ? argv[1] : "/mnt/test";
    int run_sec = (argc > 2) ? atoi(argv[2]) : 10;

    struct torture_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.path, sizeof(ctx.path), "%s/stress_mixed_isize.dat", dir);
    unlink(ctx.path);

    int fd = open(ctx.path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror("create torture file"); return 1; }
    char init64k[65536];
    memset(init64k, 0x11, sizeof(init64k));
    if (write(fd, init64k, sizeof(init64k)) != (ssize_t)sizeof(init64k)) {
        perror("init write");
        return 1;
    }
    fsync(fd);
    close(fd);
    atomic_store(&ctx.next_off, 65536);

    pthread_t t_dio1, t_dio2, t_buf, t_mmap, t_trunc, t_stat;
    pthread_create(&t_dio1,  NULL, uring_dio_extender,   &ctx);
    pthread_create(&t_dio2,  NULL, uring_dio_extender,   &ctx);
    pthread_create(&t_buf,   NULL, buffered_extender,    &ctx);
    pthread_create(&t_mmap,  NULL, mmap_mutator,         &ctx);
    pthread_create(&t_trunc, NULL, truncate_punch_racer, &ctx);
    pthread_create(&t_stat,  NULL, stat_and_read_auditor,&ctx);

    sleep((unsigned)run_sec);
    atomic_store_explicit(&ctx.stop, true, memory_order_release);

    pthread_join(t_dio1,  NULL);
    pthread_join(t_dio2,  NULL);
    pthread_join(t_buf,   NULL);
    pthread_join(t_mmap,  NULL);
    pthread_join(t_trunc, NULL);
    pthread_join(t_stat,  NULL);

    printf("STRESS_MIXED_ISIZE sec=%d async_dio_cqes=%lu single_sqe_dsync=%lu buf_writes=%lu mmap_syncs=%lu truncs=%lu fstats=%lu fatal_errs=%lu\n",
           run_sec,
           (unsigned long)atomic_load(&ctx.async_dio_ops),
           (unsigned long)atomic_load(&ctx.dsync_ops),
           (unsigned long)atomic_load(&ctx.buf_ops),
           (unsigned long)atomic_load(&ctx.mmap_ops),
           (unsigned long)atomic_load(&ctx.trunc_ops),
           (unsigned long)atomic_load(&ctx.stat_ops),
           (unsigned long)atomic_load(&ctx.fatal_errs));

    return atomic_load(&ctx.fatal_errs) == 0 ? 0 : 1;
}
