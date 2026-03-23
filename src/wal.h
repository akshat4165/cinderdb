/* Write-ahead log: a sequence of  crc32c(len||payload) | len | payload. */
#ifndef CDB_WAL_H
#define CDB_WAL_H

#include "util.h"

cdb_status wal_create(const char *path, int *fd);
cdb_status wal_append(int fd, buf *scratch, slice payload);
/*
 * Calls fn for each intact record. A bad record ends the log. If `last` is
 * true that is a normal torn tail from a crash and replay succeeds; older logs
 * were synced before their successor was created, so there it is corruption.
 */
cdb_status wal_replay(const char *path, bool last, cdb_status (*fn)(void *, slice), void *arg);

#endif
