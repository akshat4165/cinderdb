/* Database internals shared by db.c (open/write/get), compact.c and dbiter.c. */
#ifndef CDB_DB_H
#define CDB_DB_H

#include "memtable.h"
#include "table.h"

#include <pthread.h>
#include <stdatomic.h>

enum {
    LEVELS = 7,
    L0_COMPACT = 4, /* start merging level 0 at this many files */
    L0_STALL = 12   /* make writers wait at this many */
};

/*
 * A version is an immutable list of the tables that make up the database.
 * Readers pin one with a reference and then work without locks; compaction
 * installs a new version instead of modifying the current one.
 * Level 0 is newest-first and tables may overlap; deeper levels are sorted by
 * key, and a user key appears in at most one table per level.
 */
typedef struct version {
    int refs;
    int n[LEVELS];
    table **files[LEVELS];
} version;

/* A memtable shared between the write path, the flusher and readers. */
typedef struct { memtable *m; int refs; } memref;

struct cdb_snapshot {
    uint64_t seq;
    cdb_snapshot *prev, *next;
};

struct cdb_batch {
    buf rep; /* le64 seq | le32 count | entries */
    size_t payload;
};
enum { BATCH_HDR = 12 };

typedef struct writer {
    cdb_batch *batch; /* NULL: just rotate the memtable */
    bool sync, done;
    cdb_status st;
    pthread_cond_t cv;
    struct writer *next;
} writer;

struct cdb {
    char *path;
    cdb_options opt;
    int lock_fd;

    pthread_mutex_t mu; /* guards everything below unless noted */
    pthread_cond_t bg_cv;   /* wakes the background thread */
    pthread_cond_t done_cv; /* background work finished */
    pthread_t bg;
    bool closing, manual, bg_busy;
    cdb_status bg_err; /* sticky: after a failed write nothing is trusted */

    memref *mem, *imm; /* active, and full one being flushed */
    _Atomic bool has_imm;
    int wal_fd;        /* used by the head writer without the lock */
    buf wal_scratch, group;
    uint64_t log_num; /* log backing mem */
    uint64_t imm_log; /* log backing imm */
    uint64_t next_file, last_seq;

    version *cur;
    buf cursor[LEVELS]; /* last key compacted per level, for round robin */
    cdb_snapshot snaps; /* list head; snaps.next is the oldest */
    writer *wq_head, *wq_tail;

    cdb_stats stats; /* user-visible counters */
    _Atomic uint64_t written;
};

/* All of these require db->mu. */
version *version_clone(const version *v); /* takes references on tables */
void version_insert(version *v, int level, table *t); /* adopts t */
void version_unref(version *v);
void memref_unref(memref *r);
void db_install(cdb *db, version *v);
uint64_t level_bytes(const version *v, int level);

char *db_file(const cdb *db, uint64_t num, const char *ext); /* malloc'd */
/* Atomically replaces the MANIFEST. Call without the lock. */
cdb_status manifest_write(const cdb *db, const version *v, uint64_t log_num, uint64_t next_file,
                          uint64_t last_seq);
cdb_status manifest_read(cdb *db, version **out);

/* Writes all of m to a new table. No lock needed. */
cdb_status write_mem_table(cdb *db, const memtable *m, uint64_t num, table **out);
void *bg_main(void *db);

iter *level_iter(table **files, int n); /* files must stay pinned */
iter *merge_iter(iter **kids, int n);   /* adopts the children, not the array */

#endif
