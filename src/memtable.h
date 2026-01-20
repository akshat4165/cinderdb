/* In-memory sorted write buffer: a skip list in an arena.
 * One writer at a time, any number of concurrent lock-free readers. */
#ifndef CDB_MEMTABLE_H
#define CDB_MEMTABLE_H

#include "util.h"

typedef struct memtable memtable;

memtable *mem_new(void);
void mem_free(memtable *m);
void mem_add(memtable *m, uint64_t seq, int type, slice user, slice val);
size_t mem_bytes(const memtable *m);
bool mem_empty(const memtable *m);
/* Finds the newest entry for lookup's user key at or below its sequence.
 * Returns true if one exists; *type tells a value from a tombstone. */
bool mem_get(const memtable *m, slice lookup, int *type, slice *val);
iter *mem_iter(const memtable *m);

#endif
