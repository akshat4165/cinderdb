/* Byte-level helpers shared by every module. */
#ifndef CDB_UTIL_H
#define CDB_UTIL_H

#include "cinder.h"
#include <string.h>

typedef struct { const uint8_t *p; size_t n; } slice;
typedef struct { uint8_t *p; size_t n, cap; } buf;

/* Out of memory is fatal: there is no useful way to continue a half-finished
 * compaction, and the on-disk state is always recoverable. */
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t sz);
void *xrealloc(void *p, size_t n);

void buf_reserve(buf *b, size_t extra);
void buf_append(buf *b, const void *p, size_t n);
void buf_free(buf *b);
void buf_varint(buf *b, uint64_t v);
void buf_u32(buf *b, uint32_t v);
void buf_u64(buf *b, uint64_t v);

/* Decode a varint; returns the next byte, or NULL if truncated/overlong. */
const uint8_t *get_varint(const uint8_t *p, const uint8_t *end, uint64_t *v);

/* All on-disk integers are little endian regardless of host. */
static inline void put_u32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static inline void put_u64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static inline uint32_t get_u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint64_t get_u64(const uint8_t *p) {
    return (uint64_t)get_u32(p) | (uint64_t)get_u32(p + 4) << 32;
}

uint32_t crc32c(uint32_t crc, const void *p, size_t n);
uint32_t crc32c_sw(uint32_t crc, const void *p, size_t n);
uint64_t hash64(const void *p, size_t n);

static inline int slice_cmp(slice a, slice b) {
    size_t n = a.n < b.n ? a.n : b.n;
    int c = n ? memcmp(a.p, b.p, n) : 0;
    return c ? c : (a.n > b.n) - (a.n < b.n);
}

/*
 * Internal keys. Every write gets a sequence number; what is stored is
 *     user_key || le64(seq << 8 | type)
 * ordered by user key ascending, then sequence DESCENDING, so a seek to
 * (key, snapshot_seq) lands on the newest version visible to that snapshot.
 */
enum { T_DEL = 0, T_PUT = 1 };
#define MAX_SEQ ((UINT64_C(1) << 56) - 1)

static inline uint64_t make_tag(uint64_t seq, int type) { return seq << 8 | (uint64_t)type; }
static inline slice ikey_user(slice k) { return (slice){k.p, k.n - 8}; }
static inline uint64_t ikey_tag(slice k) { return get_u64(k.p + k.n - 8); }
static inline int ikey_cmp(slice a, slice b) {
    int c = slice_cmp(ikey_user(a), ikey_user(b));
    if (c) return c;
    uint64_t x = ikey_tag(a), y = ikey_tag(b);
    return (x < y) - (x > y);
}
static inline void ikey_build(buf *b, slice user, uint64_t tag) {
    b->n = 0;
    buf_append(b, user.p, user.n);
    buf_u64(b, tag);
}

/* File helpers. */
cdb_status write_all(int fd, const void *p, size_t n);
cdb_status sync_fd(int fd, bool full);
cdb_status sync_dir(const char *path);

/* Polymorphic internal iterator: memtables, tables, levels and merges all
 * look alike. key is an internal key. `valid` is false at the end or on error. */
typedef struct iter iter;
typedef struct {
    void (*seek)(iter *, slice ikey); /* ikey.p == NULL: seek to first */
    void (*next)(iter *);
    void (*free)(iter *);
} iter_ops;
struct iter {
    const iter_ops *ops;
    slice key, val;
    bool valid;
    cdb_status st;
};

#endif
