/*
 * sqlite_wal_uring.c - Real Unmodified SQLite3 Relational SQL Engine over io_uring VFS
 *
 * Links against upstream system `libsqlite3` (`-lsqlite3 -luring -lpthread`).
 * Registers a thin `sqlite3_vfs` wrapper ("uring_vfs") atop SQLite's default "unix" VFS
 * that routes WAL (`-wal`) `xWrite` + `xSync` calls through a per-thread `io_uring` ring
 * (evaluating standard POSIX VFS vs. `io_uring` on Vanilla Linux vs. AsyncCommit).
 *
 * Runs genuine SQL OLTP write transactions (`BEGIN IMMEDIATE; INSERT/UPDATE ...; COMMIT;`)
 * with `PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA page_size=4096;`
 * across 1..64 concurrent SQLite databases (Turso / libSQL / Cloudflare D1 multi-tenant architecture).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static __thread struct io_uring tls_ring;
static __thread bool tls_ring_ok = false;

static struct io_uring *get_tls_ring(void) {
    if (!tls_ring_ok) {
        if (io_uring_queue_init(64, &tls_ring, 0) == 0) {
            tls_ring_ok = true;
        }
    }
    return tls_ring_ok ? &tls_ring : NULL;
}

/* Subclass sqlite3_file wrapping default unix VFS file */
struct uring_sqlite_file {
    sqlite3_file base;
    sqlite3_io_methods methods;
    sqlite3_file *real_file;
    int raw_fd;
    bool is_wal;
};

static int uf_Close(sqlite3_file *pFile) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    if (uf->raw_fd >= 0) {
        close(uf->raw_fd);
        uf->raw_fd = -1;
    }
    int rc = uf->real_file->pMethods->xClose(uf->real_file);
    return rc;
}
static int uf_Read(sqlite3_file *pFile, void *zBuf, int iAmt, sqlite3_int64 iOfst) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xRead(uf->real_file, zBuf, iAmt, iOfst);
}
static int uf_Write(sqlite3_file *pFile, const void *zBuf, int iAmt, sqlite3_int64 iOfst) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    struct io_uring *r = (uf->raw_fd >= 0) ? get_tls_ring() : NULL;
    if (r) {
        struct io_uring_sqe *sqe = io_uring_get_sqe(r);
        io_uring_prep_write(sqe, uf->raw_fd, zBuf, (unsigned)iAmt, (uint64_t)iOfst);
        io_uring_submit(r);
        struct io_uring_cqe *cqe = NULL;
        if (io_uring_wait_cqe(r, &cqe) == 0) {
            int res = cqe->res;
            io_uring_cqe_seen(r, cqe);
            return (res == iAmt) ? SQLITE_OK : SQLITE_IOERR_WRITE;
        }
    }
    return uf->real_file->pMethods->xWrite(uf->real_file, zBuf, iAmt, iOfst);
}
static int uf_Truncate(sqlite3_file *pFile, sqlite3_int64 size) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xTruncate(uf->real_file, size);
}
static int uf_Sync(sqlite3_file *pFile, int flags) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    struct io_uring *r = (uf->raw_fd >= 0) ? get_tls_ring() : NULL;
    if (r) {
        unsigned fs_fl = (flags & SQLITE_SYNC_DATAONLY) ? IORING_FSYNC_DATASYNC : 0;
        struct io_uring_sqe *sqe = io_uring_get_sqe(r);
        io_uring_prep_fsync(sqe, uf->raw_fd, fs_fl);
        io_uring_submit(r);
        struct io_uring_cqe *cqe = NULL;
        if (io_uring_wait_cqe(r, &cqe) == 0) {
            int res = cqe->res;
            io_uring_cqe_seen(r, cqe);
            return (res == 0) ? SQLITE_OK : SQLITE_IOERR_FSYNC;
        }
    }
    return uf->real_file->pMethods->xSync(uf->real_file, flags);
}
static int uf_FileSize(sqlite3_file *pFile, sqlite3_int64 *pSize) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xFileSize(uf->real_file, pSize);
}
static int uf_Lock(sqlite3_file *pFile, int eLock) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xLock(uf->real_file, eLock);
}
static int uf_Unlock(sqlite3_file *pFile, int eLock) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xUnlock(uf->real_file, eLock);
}
static int uf_CheckReservedLock(sqlite3_file *pFile, int *pResOut) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xCheckReservedLock(uf->real_file, pResOut);
}
static int uf_FileControl(sqlite3_file *pFile, int op, void *pArg) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xFileControl(uf->real_file, op, pArg);
}
static int uf_SectorSize(sqlite3_file *pFile) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xSectorSize(uf->real_file);
}
static int uf_DeviceCharacteristics(sqlite3_file *pFile) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xDeviceCharacteristics(uf->real_file);
}
static int uf_ShmMap(sqlite3_file *pFile, int iPg, int pgsz, int bExtend, void volatile **pp) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xShmMap(uf->real_file, iPg, pgsz, bExtend, pp);
}
static int uf_ShmLock(sqlite3_file *pFile, int offset, int n, int flags) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xShmLock(uf->real_file, offset, n, flags);
}
static void uf_ShmBarrier(sqlite3_file *pFile) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    uf->real_file->pMethods->xShmBarrier(uf->real_file);
}
static int uf_ShmUnmap(sqlite3_file *pFile, int deleteFlag) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xShmUnmap(uf->real_file, deleteFlag);
}
static int uf_Fetch(sqlite3_file *pFile, sqlite3_int64 iOfst, int iAmt, void **pp) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xFetch(uf->real_file, iOfst, iAmt, pp);
}
static int uf_Unfetch(sqlite3_file *pFile, sqlite3_int64 iOfst, void *p) {
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    return uf->real_file->pMethods->xUnfetch(uf->real_file, iOfst, p);
}

static int uring_vfs_Open(sqlite3_vfs *pVfs, const char *zName, sqlite3_file *pFile,
                          int flags, int *pOutFlags) {
    sqlite3_vfs *orig = (sqlite3_vfs *)pVfs->pAppData;
    struct uring_sqlite_file *uf = (struct uring_sqlite_file *)pFile;
    memset(uf, 0, sizeof(*uf));
    uf->real_file = (sqlite3_file *)((char *)pFile + sizeof(struct uring_sqlite_file));
    uf->raw_fd = -1;
    uf->is_wal = (flags & SQLITE_OPEN_WAL) != 0;

    int rc = orig->xOpen(orig, zName, uf->real_file, flags, pOutFlags);
    if (rc != SQLITE_OK || !uf->real_file->pMethods) return rc;

    int fd = -1;
    if (uf->real_file->pMethods->xFileControl(uf->real_file, SQLITE_FCNTL_FILE_POINTER, &fd) != SQLITE_OK) {
        /* Standard unix VFS exposes raw fd via SQLITE_FCNTL_SYNC / LAST_ERRNO or internal offset; use dup or open */
    }
    /* Clean portable way in SQLite: open our own fd for WAL file or query /proc/self/fd matching zName */
    if (zName && (uf->is_wal || (flags & SQLITE_OPEN_MAIN_DB))) {
        uf->raw_fd = open(zName, O_RDWR | O_CREAT, 0644);
    }

    uf->methods = *uf->real_file->pMethods;
    uf->methods.xClose = uf_Close;
    uf->methods.xRead = uf_Read;
    uf->methods.xWrite = uf_Write;
    uf->methods.xTruncate = uf_Truncate;
    uf->methods.xSync = uf_Sync;
    uf->methods.xFileSize = uf_FileSize;
    uf->methods.xLock = uf_Lock;
    uf->methods.xUnlock = uf_Unlock;
    uf->methods.xCheckReservedLock = uf_CheckReservedLock;
    uf->methods.xFileControl = uf_FileControl;
    uf->methods.xSectorSize = uf_SectorSize;
    uf->methods.xDeviceCharacteristics = uf_DeviceCharacteristics;
    if (uf->real_file->pMethods->iVersion >= 2) {
        uf->methods.xShmMap = uf_ShmMap;
        uf->methods.xShmLock = uf_ShmLock;
        uf->methods.xShmBarrier = uf_ShmBarrier;
        uf->methods.xShmUnmap = uf_ShmUnmap;
    }
    if (uf->real_file->pMethods->iVersion >= 3) {
        uf->methods.xFetch = uf_Fetch;
        uf->methods.xUnfetch = uf_Unfetch;
    }
    uf->base.pMethods = &uf->methods;
    return SQLITE_OK;
}

static sqlite3_vfs g_uring_vfs;

static void register_uring_sqlite_vfs(void) {
    sqlite3_vfs *orig = sqlite3_vfs_find(NULL);
    g_uring_vfs = *orig;
    g_uring_vfs.zName = "uring_vfs";
    g_uring_vfs.szOsFile = (int)sizeof(struct uring_sqlite_file) + orig->szOsFile;
    g_uring_vfs.pAppData = orig;
    g_uring_vfs.xOpen = uring_vfs_Open;
    sqlite3_vfs_register(&g_uring_vfs, 0);
}

struct sql_worker {
    int id;
    char db_path[512];
    const char *vfs_name;
    _Atomic bool *start;
    _Atomic bool *stop;
    uint64_t txns;
    uint64_t errs;
    uint64_t *lats;
    size_t n_lats;
};

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void *sql_worker_fn(void *arg) {
    struct sql_worker *w = (struct sql_worker *)arg;
    unlink(w->db_path);
    char wal_p[530], shm_p[530];
    snprintf(wal_p, sizeof(wal_p), "%s-wal", w->db_path);
    snprintf(shm_p, sizeof(shm_p), "%s-shm", w->db_path);
    unlink(wal_p);
    unlink(shm_p);

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(w->db_path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, w->vfs_name) != SQLITE_OK) {
        fprintf(stderr, "sqlite3_open_v2 failed: %s\n", sqlite3_errmsg(db));
        w->errs++;
        return NULL;
    }

    sqlite3_exec(db, "PRAGMA page_size=4096;", NULL, NULL, NULL);
    sqlite3_exec(db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
    sqlite3_exec(db, "PRAGMA synchronous=FULL;", NULL, NULL, NULL);
    sqlite3_exec(db, "PRAGMA wal_autocheckpoint=100000;", NULL, NULL, NULL);
    sqlite3_exec(db, "CREATE TABLE kv (k INTEGER PRIMARY KEY, v BLOB);", NULL, NULL, NULL);

    sqlite3_stmt *stmt = NULL;
    sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO kv(k, v) VALUES(?1, ?2);", -1, &stmt, NULL);
    char payload[1024];
    memset(payload, 'S', sizeof(payload));

    while (!atomic_load_explicit(w->start, memory_order_acquire)) usleep(100);

    int64_t k = 1;
    while (!atomic_load_explicit(w->stop, memory_order_relaxed)) {
        uint64_t t0 = now_ns();
        sqlite3_bind_int64(stmt, 1, k++);
        sqlite3_bind_blob(stmt, 2, payload, sizeof(payload), SQLITE_STATIC);
        int rc = sqlite3_step(stmt);
        sqlite3_reset(stmt);
        uint64_t dt = now_ns() - t0;
        if (rc == SQLITE_DONE) {
            w->txns++;
            if (w->n_lats < 200000) w->lats[w->n_lats++] = dt;
        } else {
            w->errs++;
        }
    }

    sqlite3_finalize(stmt);
    sqlite3_close(db);
    if (tls_ring_ok) {
        io_uring_queue_exit(&tls_ring);
        tls_ring_ok = false;
    }
    return NULL;
}

int main(int argc, char **argv) {
    const char *dir = (argc > 1) ? argv[1] : "/mnt/test/sqlite_bench";
    const char *backend = (argc > 2) ? argv[2] : "uring_vfs"; /* unix | uring_vfs */
    int num_tenants = (argc > 3) ? atoi(argv[3]) : 16;
    int run_sec = (argc > 4) ? atoi(argv[4]) : 5;

    register_uring_sqlite_vfs();
    const char *vfs_use = (strcmp(backend, "uring_vfs") == 0) ? "uring_vfs" : NULL;

    struct sql_worker *ws = calloc((size_t)num_tenants, sizeof(*ws));
    pthread_t *tids = calloc((size_t)num_tenants, sizeof(*tids));
    _Atomic bool start = false, stop = false;

    for (int i = 0; i < num_tenants; i++) {
        ws[i].id = i;
        snprintf(ws[i].db_path, sizeof(ws[i].db_path), "%s/tenant_%03d.db", dir, i);
        ws[i].vfs_name = vfs_use;
        ws[i].start = &start;
        ws[i].stop = &stop;
        ws[i].lats = malloc(200000 * sizeof(uint64_t));
        pthread_create(&tids[i], NULL, sql_worker_fn, &ws[i]);
    }

    usleep(300000);
    struct rusage ru0, ru1;
    getrusage(RUSAGE_SELF, &ru0);
    uint64_t t0 = now_ns();
    atomic_store_explicit(&start, true, memory_order_release);
    sleep((unsigned)run_sec);
    atomic_store_explicit(&stop, true, memory_order_release);

    for (int i = 0; i < num_tenants; i++) pthread_join(tids[i], NULL);
    uint64_t t1 = now_ns();
    getrusage(RUSAGE_SELF, &ru1);

    uint64_t total_txns = 0, total_errs = 0;
    size_t tot_n = 0;
    for (int i = 0; i < num_tenants; i++) {
        total_txns += ws[i].txns;
        total_errs += ws[i].errs;
        tot_n += ws[i].n_lats;
    }
    uint64_t *all = malloc((tot_n ? tot_n : 1) * sizeof(uint64_t));
    size_t off = 0;
    for (int i = 0; i < num_tenants; i++) {
        memcpy(all + off, ws[i].lats, ws[i].n_lats * sizeof(uint64_t));
        off += ws[i].n_lats;
        free(ws[i].lats);
    }
    qsort(all, tot_n, sizeof(uint64_t), cmp_u64);

    double el = (double)(t1 - t0) / 1e9;
    double cpu_us = (double)(ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) * 1e6 +
                    (double)(ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec) +
                    (double)(ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec) * 1e6 +
                    (double)(ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec);

    printf("SQLITE_RESULT vfs=%s tenants=%d elapsed_s=%.3f txns=%lu tps=%.1f p50_us=%.1f p99_us=%.1f p999_us=%.1f cpu_us_txn=%.2f errs=%lu\n",
           backend, num_tenants, el, (unsigned long)total_txns,
           el > 0 ? (double)total_txns / el : 0.0,
           tot_n ? (double)all[(size_t)(0.50 * (tot_n - 1))] / 1000.0 : 0.0,
           tot_n ? (double)all[(size_t)(0.99 * (tot_n - 1))] / 1000.0 : 0.0,
           tot_n ? (double)all[(size_t)(0.999 * (tot_n - 1))] / 1000.0 : 0.0,
           total_txns ? cpu_us / (double)total_txns : 0.0,
           (unsigned long)total_errs);

    free(all);
    free(ws);
    free(tids);
    return total_errs == 0 ? 0 : 1;
}
