#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static void oom(void) {
    fputs("cinderdb: out of memory\n", stderr);
    abort();
}
void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) oom();
    return p;
}
void *xcalloc(size_t n, size_t sz) {
    void *p = calloc(n ? n : 1, sz);
    if (!p) oom();
    return p;
}
void *xrealloc(void *q, size_t n) {
    void *p = realloc(q, n ? n : 1);
    if (!p) oom();
    return p;
}

void buf_reserve(buf *b, size_t extra) {
    if (b->cap - b->n >= extra) return;
    size_t cap = b->cap ? b->cap : 64;
    while (cap - b->n < extra) cap *= 2;
    b->p = xrealloc(b->p, cap);
    b->cap = cap;
}
void buf_append(buf *b, const void *p, size_t n) {
    if (!n) return;
    buf_reserve(b, n);
    memcpy(b->p + b->n, p, n);
    b->n += n;
}
void buf_free(buf *b) {
    free(b->p);
    *b = (buf){0};
}
void buf_varint(buf *b, uint64_t v) {
    uint8_t t[10];
    size_t n = 0;
    for (; v >= 0x80; v >>= 7) t[n++] = (uint8_t)(v | 0x80);
    t[n++] = (uint8_t)v;
    buf_append(b, t, n);
}
void buf_u32(buf *b, uint32_t v) {
    uint8_t t[4];
    put_u32(t, v);
    buf_append(b, t, 4);
}
void buf_u64(buf *b, uint64_t v) {
    uint8_t t[8];
    put_u64(t, v);
    buf_append(b, t, 8);
}
const uint8_t *get_varint(const uint8_t *p, const uint8_t *end, uint64_t *v) {
    uint64_t r = 0;
    for (int shift = 0; shift < 64 && p < end; shift += 7) {
        uint8_t c = *p++;
        r |= (uint64_t)(c & 0x7f) << shift;
        if (!(c & 0x80)) {
            *v = r;
            return p;
        }
    }
    return NULL;
}

/* ---- CRC-32C: hardware instructions where available, table otherwise ---- */

static uint32_t crc_table[256];
static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? c >> 1 ^ 0x82f63b78u : c >> 1;
        crc_table[i] = c;
    }
}
uint32_t crc32c_sw(uint32_t crc, const void *data, size_t n) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, crc_init);
    const uint8_t *p = data;
    crc = ~crc;
    while (n--) crc = crc_table[(crc ^ *p++) & 0xff] ^ crc >> 8;
    return ~crc;
}

#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
uint32_t crc32c(uint32_t crc, const void *data, size_t n) {
    const uint8_t *p = data;
    crc = ~crc;
    for (; n >= 8; n -= 8, p += 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        crc = __crc32cd(crc, v);
    }
    while (n--) crc = __crc32cb(crc, *p++);
    return ~crc;
}
#elif defined(__x86_64__)
#include <nmmintrin.h>
__attribute__((target("sse4.2"))) static uint32_t crc_sse42(uint32_t crc, const uint8_t *p,
                                                            size_t n) {
    uint64_t c = ~crc;
    for (; n >= 8; n -= 8, p += 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        c = _mm_crc32_u64(c, v);
    }
    uint32_t r = (uint32_t)c;
    while (n--) r = _mm_crc32_u8(r, *p++);
    return ~r;
}
uint32_t crc32c(uint32_t crc, const void *p, size_t n) {
    return __builtin_cpu_supports("sse4.2") ? crc_sse42(crc, p, n) : crc32c_sw(crc, p, n);
}
#else
uint32_t crc32c(uint32_t crc, const void *p, size_t n) { return crc32c_sw(crc, p, n); }
#endif

/* Multiply-xorshift hash for the bloom filters. The value is persisted, so it
 * must not depend on host endianness: words are assembled explicitly. */
uint64_t hash64(const void *data, size_t n) {
    const uint8_t *p = data;
    const uint64_t m = UINT64_C(0x9fb21c651e98df25);
    uint64_t h = UINT64_C(0x9e3779b97f4a7c15) ^ (uint64_t)n * m;
    while (n) {
        uint8_t t[8] = {0};
        size_t k = n < 8 ? n : 8;
        memcpy(t, p, k);
        h = (h ^ get_u64(t)) * m;
        h ^= h >> 32;
        p += k;
        n -= k;
    }
    h *= m;
    return h ^ h >> 29;
}

/* ---- files ---- */

cdb_status write_all(int fd, const void *data, size_t n) {
    const uint8_t *p = data;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return CDB_IO;
        }
        p += w;
        n -= (size_t)w;
    }
    return CDB_OK;
}

cdb_status sync_fd(int fd, bool full) {
#ifdef F_FULLFSYNC
    /* On macOS fsync() does not flush the drive's write cache. */
    if (full && fcntl(fd, F_FULLFSYNC) == 0) return CDB_OK;
#else
    (void)full;
#endif
    /* Not retried: after a failed fsync the kernel may have dropped the dirty
     * pages, so a second "successful" fsync would prove nothing. */
    return fsync(fd) == 0 ? CDB_OK : CDB_IO;
}

/* Creating or renaming a file is durable only once its directory is synced. */
cdb_status sync_dir(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return CDB_IO;
    cdb_status st = fsync(fd) == 0 ? CDB_OK : CDB_IO;
    close(fd);
    return st;
}

const char *cdb_strerror(cdb_status s) {
    switch (s) {
    case CDB_OK: return "ok";
    case CDB_NOTFOUND: return "not found";
    case CDB_CORRUPTION: return "corruption detected";
    case CDB_IO: return "I/O error";
    case CDB_INVALID: return "invalid argument";
    case CDB_BUSY: return "database is locked by another process";
    }
    return "unknown";
}
