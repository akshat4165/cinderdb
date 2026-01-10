/*
 * cinderdb - an embedded, crash-safe, ordered key-value store.
 *
 * A database is a directory. One process may have it open at a time; within
 * that process every function here may be called from any thread, except that
 * a single iterator or batch must not be shared between threads without
 * external locking.
 */
#ifndef CINDER_H
#define CINDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    CDB_OK = 0,
    CDB_NOTFOUND,   /* key does not exist */
    CDB_CORRUPTION, /* a checksum or structural check failed */
    CDB_IO,         /* the operating system reported an error */
    CDB_INVALID,    /* bad argument */
    CDB_BUSY        /* database is open in another process */
} cdb_status;

typedef struct cdb cdb;
typedef struct cdb_batch cdb_batch;
typedef struct cdb_snapshot cdb_snapshot;
typedef struct cdb_iter cdb_iter;

typedef struct {
    size_t memtable_bytes; /* flush threshold; default 4 MiB */
    size_t table_bytes;    /* target SSTable size; default 2 MiB */
    size_t level1_bytes;   /* size limit of level 1; each deeper is 10x */
    bool full_fsync;       /* macOS: use F_FULLFSYNC, flushing the drive cache */
} cdb_options;

typedef struct {
    int files[7];
    uint64_t bytes[7];
    uint64_t flushes, compactions, stalls;
    uint64_t user_bytes;    /* key+value bytes accepted from callers */
    uint64_t written_bytes; /* bytes written to WAL and tables */
    uint64_t wal_syncs, write_groups, writes;
} cdb_stats;

/* Pass opts = NULL for defaults. Creates the directory if needed. */
cdb_status cdb_open(const char *path, const cdb_options *opts, cdb **out);
/* All iterators and snapshots must be released first. */
void cdb_close(cdb *db);

/* sync = true: the write is on stable storage when the call returns. */
cdb_status cdb_put(cdb *db, const void *k, size_t kn, const void *v, size_t vn, bool sync);
cdb_status cdb_delete(cdb *db, const void *k, size_t kn, bool sync);
/* snap may be NULL (read latest). On CDB_OK the caller frees *val. */
cdb_status cdb_get(cdb *db, const cdb_snapshot *snap, const void *k, size_t kn,
                   void **val, size_t *vn);

/* Batches are applied atomically: after a crash, all or nothing is visible. */
cdb_batch *cdb_batch_new(void);
cdb_status cdb_batch_put(cdb_batch *b, const void *k, size_t kn, const void *v, size_t vn);
cdb_status cdb_batch_delete(cdb_batch *b, const void *k, size_t kn);
void cdb_batch_clear(cdb_batch *b);
void cdb_batch_free(cdb_batch *b);
cdb_status cdb_write(cdb *db, cdb_batch *b, bool sync);

/* A snapshot is a frozen, consistent view of the database. */
cdb_snapshot *cdb_snapshot_get(cdb *db);
void cdb_snapshot_release(cdb *db, cdb_snapshot *s);

/* Forward iterators, in byte order of keys. The view is fixed at creation. */
cdb_iter *cdb_iter_new(cdb *db, const cdb_snapshot *snap);
void cdb_iter_first(cdb_iter *it);
void cdb_iter_seek(cdb_iter *it, const void *k, size_t kn); /* first key >= k */
void cdb_iter_next(cdb_iter *it);
bool cdb_iter_valid(const cdb_iter *it);
/* Valid until the iterator next moves. */
const void *cdb_iter_key(const cdb_iter *it, size_t *n);
const void *cdb_iter_value(const cdb_iter *it, size_t *n);
/* Check after the loop: distinguishes "end of data" from "read error". */
cdb_status cdb_iter_status(const cdb_iter *it);
void cdb_iter_free(cdb_iter *it);

cdb_status cdb_flush(cdb *db);       /* write the memtable to a table */
cdb_status cdb_compact_all(cdb *db); /* merge everything to one level */
void cdb_get_stats(cdb *db, cdb_stats *out);
const char *cdb_strerror(cdb_status s);

#endif
