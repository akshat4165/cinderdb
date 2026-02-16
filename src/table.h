/*
 * SSTable: an immutable sorted file.
 *
 *   [data block]... [filter] [index block] [footer]
 *
 * A block is prefix-compressed entries, then restart offsets, then their count;
 * every block on disk is followed by its CRC-32C. The index maps each block's
 * last key to its position. The filter is a bloom filter over user keys.
 */
#ifndef CDB_TABLE_H
#define CDB_TABLE_H

#include "util.h"

typedef struct table {
    uint64_t num;             /* file number */
    uint64_t size;
    const uint8_t *map;       /* whole file, read-only */
    slice index, filter;      /* point into map */
    uint8_t *lo, *hi;         /* smallest / largest internal keys (owned) */
    size_t lo_n, hi_n;
    char *path;
    int refs;                 /* guarded by the database mutex */
    bool obsolete;            /* unlink on last unref */
} table;

typedef struct tbuilder tbuilder;
cdb_status tb_new(const char *path, tbuilder **out);
cdb_status tb_add(tbuilder *b, slice ikey, slice val); /* strictly increasing */
uint64_t tb_size(const tbuilder *b);
/* Finishes, syncs and closes the file. */
cdb_status tb_finish(tbuilder *b, bool full_sync);
void tb_free(tbuilder *b); /* also abandons an unfinished build */

cdb_status table_open(const char *path, uint64_t num, table **out);
void table_ref(table *t);
void table_unref(table *t);
static inline slice table_lo(const table *t) { return (slice){t->lo, t->lo_n}; }
static inline slice table_hi(const table *t) { return (slice){t->hi, t->hi_n}; }

/* CDB_OK: type and val describe the newest visible entry (val points into the
 * mapping). CDB_NOTFOUND: this table says nothing about the key. */
cdb_status table_get(const table *t, slice lookup, int *type, slice *val);
iter *table_iter(const table *t);

#endif
