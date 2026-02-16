#include "table.h"

#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { BLOCK_TARGET = 4096, RESTART_EVERY = 16, FOOTER = 56, BLOOM_BITS = 10, BLOOM_K = 7 };
static const uint64_t MAGIC = UINT64_C(0x3142445265646e69); /* "inde" "RDB1" */

/* ---- block building ---- */

typedef struct { buf data, restarts, last; int since; } bbuilder;

static void bb_add(bbuilder *b, slice k, slice v) {
    size_t shared = 0;
    if (b->data.n && b->since < RESTART_EVERY) {
        size_t lim = b->last.n < k.n ? b->last.n : k.n;
        while (shared < lim && b->last.p[shared] == k.p[shared]) shared++;
        b->since++;
    } else {
        buf_u32(&b->restarts, (uint32_t)b->data.n);
        b->since = 1;
    }
    buf_varint(&b->data, shared);
    buf_varint(&b->data, k.n - shared);
    buf_varint(&b->data, v.n);
    buf_append(&b->data, k.p + shared, k.n - shared);
    buf_append(&b->data, v.p, v.n);
    b->last.n = 0;
    buf_append(&b->last, k.p, k.n);
}
static void bb_finish(bbuilder *b) {
    uint32_t n = (uint32_t)(b->restarts.n / 4);
    buf_append(&b->data, b->restarts.p, b->restarts.n);
    buf_u32(&b->data, n);
}
static void bb_reset(bbuilder *b) {
    b->data.n = b->restarts.n = b->last.n = 0;
    b->since = 0;
}
static void bb_free(bbuilder *b) {
    buf_free(&b->data);
    buf_free(&b->restarts);
    buf_free(&b->last);
}

/* ---- table building ---- */

struct tbuilder {
    int fd;
    uint64_t off;
    buf out; /* write coalescing */
    bbuilder data, index;
    uint64_t *hashes;
    size_t nh, caph;
};

cdb_status tb_new(const char *path, tbuilder **out) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0) return CDB_IO;
    *out = xcalloc(1, sizeof **out);
    (*out)->fd = fd;
    return CDB_OK;
}

static cdb_status tb_emit(tbuilder *b, slice s, uint64_t *off, uint64_t *size) {
    *off = b->off;
    *size = s.n;
    buf_append(&b->out, s.p, s.n);
    buf_u32(&b->out, crc32c(0, s.p, s.n));
    b->off += s.n + 4;
    if (b->out.n < 64 * 1024) return CDB_OK;
    cdb_status st = write_all(b->fd, b->out.p, b->out.n);
    b->out.n = 0;
    return st;
}

static cdb_status tb_flush_block(tbuilder *b) {
    if (!b->data.data.n) return CDB_OK;
    uint64_t off, size;
    bb_finish(&b->data);
    cdb_status st = tb_emit(b, (slice){b->data.data.p, b->data.data.n}, &off, &size);
    uint8_t pos[16];
    put_u64(pos, off);
    put_u64(pos + 8, size);
    bb_add(&b->index, (slice){b->data.last.p, b->data.last.n}, (slice){pos, 16});
    bb_reset(&b->data);
    return st;
}

cdb_status tb_add(tbuilder *b, slice k, slice v) {
    if (b->nh == b->caph) {
        b->caph = b->caph ? b->caph * 2 : 1024;
        b->hashes = xrealloc(b->hashes, b->caph * sizeof *b->hashes);
    }
    slice u = ikey_user(k);
    b->hashes[b->nh++] = hash64(u.p, u.n);
    bb_add(&b->data, k, v);
    return b->data.data.n >= BLOCK_TARGET ? tb_flush_block(b) : CDB_OK;
}

uint64_t tb_size(const tbuilder *b) { return b->off + b->data.data.n; }

/* Kirsch-Mitzenmacher double hashing: k probes from one 64-bit hash. */
static bool bloom_probe(uint8_t *bits, uint64_t nbits, uint64_t h, bool set) {
    uint64_t step = h >> 33 | 1;
    for (int i = 0; i < BLOOM_K; i++, h += step) {
        uint64_t b = h % nbits;
        if (set) bits[b / 8] |= (uint8_t)(1 << (b % 8));
        else if (!(bits[b / 8] & 1 << (b % 8))) return false;
    }
    return true;
}

cdb_status tb_finish(tbuilder *b, bool full_sync) {
    uint64_t foff = 0, fsize = 0, ioff = 0, isize = 0;
    cdb_status st = tb_flush_block(b);

    size_t bytes = (b->nh * BLOOM_BITS + 7) / 8 + 8;
    uint8_t *bits = xcalloc(bytes, 1);
    for (size_t i = 0; i < b->nh; i++) bloom_probe(bits, bytes * 8, b->hashes[i], true);
    if (!st) st = tb_emit(b, (slice){bits, bytes}, &foff, &fsize);
    free(bits);

    bb_finish(&b->index);
    if (!st) st = tb_emit(b, (slice){b->index.data.p, b->index.data.n}, &ioff, &isize);
    if (st) return st;

    uint8_t f[FOOTER] = {0};
    put_u64(f, foff);
    put_u64(f + 8, fsize);
    put_u64(f + 16, ioff);
    put_u64(f + 24, isize);
    put_u64(f + 32, b->nh);
    put_u32(f + 40, crc32c(0, f, 40));
    put_u64(f + 48, MAGIC);
    buf_append(&b->out, f, FOOTER);
    b->off += FOOTER;
    st = write_all(b->fd, b->out.p, b->out.n);
    if (!st) st = sync_fd(b->fd, full_sync);
    if (close(b->fd) != 0 && !st) st = CDB_IO;
    b->fd = -1;
    return st;
}

void tb_free(tbuilder *b) {
    if (!b) return;
    if (b->fd >= 0) close(b->fd);
    bb_free(&b->data);
    bb_free(&b->index);
    buf_free(&b->out);
    free(b->hashes);
    free(b);
}

/* ---- block reading ---- */

/* Every offset below comes from disk, so each is range-checked before use even
 * though the checksum already passed: a bug must not become a wild read. */
static cdb_status read_block(const table *t, uint64_t off, uint64_t size, slice *out) {
    if (off > t->size || size > t->size - off || t->size - off - size < 4) return CDB_CORRUPTION;
    const uint8_t *p = t->map + off;
    if (crc32c(0, p, size) != get_u32(p + size)) return CDB_CORRUPTION;
    *out = (slice){p, size};
    return CDB_OK;
}

typedef struct {
    slice block;
    size_t data_end; /* where entries stop and restarts begin */
    uint32_t nrestart;
    size_t next; /* offset of the entry after the current one */
    buf key;
    slice val;
    bool valid;
    cdb_status st;
} bcursor;

static void bc_fail(bcursor *c) {
    c->valid = false;
    c->st = CDB_CORRUPTION;
}
static void bc_init(bcursor *c, slice block) {
    c->block = block;
    c->valid = false;
    c->st = CDB_OK;
    c->next = 0;
    c->key.n = 0;
    if (block.n < 8) { bc_fail(c); return; }
    c->nrestart = get_u32(block.p + block.n - 4);
    if (!c->nrestart || c->nrestart > (block.n - 4) / 4) { bc_fail(c); return; }
    c->data_end = block.n - 4 - (size_t)c->nrestart * 4;
}
static void bc_next(bcursor *c) {
    if (c->st) return;
    if (c->next >= c->data_end) { c->valid = false; return; }
    const uint8_t *p = c->block.p + c->next, *end = c->block.p + c->data_end;
    uint64_t shared, rest, vn;
    if (!(p = get_varint(p, end, &shared)) || !(p = get_varint(p, end, &rest)) ||
        !(p = get_varint(p, end, &vn)) || shared > c->key.n || rest > (size_t)(end - p) ||
        vn > (size_t)(end - p) - rest || shared + rest < 8) {
        bc_fail(c);
        return;
    }
    c->key.n = shared;
    buf_append(&c->key, p, rest);
    c->val = (slice){p + rest, vn};
    c->next = (size_t)(p + rest + vn - c->block.p);
    c->valid = true;
}
static void bc_restart(bcursor *c, uint32_t i) {
    c->next = get_u32(c->block.p + c->data_end + (size_t)i * 4);
    c->key.n = 0;
    bc_next(c);
}
/* Binary search the restart points, then scan at most RESTART_EVERY entries. */
static void bc_seek(bcursor *c, slice k) {
    if (c->st) return;
    if (k.p) {
        uint32_t lo = 0, hi = c->nrestart - 1;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo + 1) / 2;
            bc_restart(c, mid);
            if (!c->valid) { bc_fail(c); return; }
            if (ikey_cmp((slice){c->key.p, c->key.n}, k) < 0) lo = mid;
            else hi = mid - 1;
        }
        bc_restart(c, lo);
        while (c->valid && ikey_cmp((slice){c->key.p, c->key.n}, k) < 0) bc_next(c);
    } else {
        bc_restart(c, 0);
    }
}

/* ---- table reading ---- */

typedef struct { iter base; const table *t; bcursor idx, dat; } table_it;

/* Load the block the index cursor points at. */
static void ti_load(table_it *it) {
    slice b;
    if (it->idx.val.n != 16) {
        it->base.st = CDB_CORRUPTION;
        return;
    }
    cdb_status st = read_block(it->t, get_u64(it->idx.val.p), get_u64(it->idx.val.p + 8), &b);
    if (st) it->base.st = st;
    else bc_init(&it->dat, b);
}
/* Skip forward over exhausted blocks and expose the current entry. */
static void ti_settle(table_it *it) {
    while (!it->base.st && !it->dat.valid) {
        if (it->dat.st) { it->base.st = it->dat.st; break; }
        bc_next(&it->idx);
        if (!it->idx.valid) { it->base.st = it->idx.st; break; }
        ti_load(it);
        if (!it->base.st) bc_seek(&it->dat, (slice){NULL, 0});
    }
    it->base.valid = !it->base.st && it->dat.valid;
    if (it->base.valid) {
        it->base.key = (slice){it->dat.key.p, it->dat.key.n};
        it->base.val = it->dat.val;
    }
}
static void ti_seek(iter *b, slice k) {
    table_it *it = (table_it *)b;
    it->base.st = CDB_OK;
    it->base.valid = false;
    bc_init(&it->idx, it->t->index);
    bc_seek(&it->idx, k);
    if (!it->idx.valid) { it->base.st = it->idx.st; return; }
    ti_load(it);
    if (it->base.st) return;
    bc_seek(&it->dat, k);
    ti_settle(it);
}
static void ti_next(iter *b) {
    table_it *it = (table_it *)b;
    bc_next(&it->dat);
    ti_settle(it);
}
static void ti_free(iter *b) {
    table_it *it = (table_it *)b;
    buf_free(&it->idx.key);
    buf_free(&it->dat.key);
    free(it);
}
iter *table_iter(const table *t) {
    static const iter_ops ops = {ti_seek, ti_next, ti_free};
    table_it *it = xcalloc(1, sizeof *it);
    it->base.ops = &ops;
    it->t = t;
    return &it->base;
}

cdb_status table_get(const table *t, slice lookup, int *type, slice *val) {
    slice u = ikey_user(lookup);
    if (!bloom_probe((uint8_t *)(uintptr_t)t->filter.p, t->filter.n * 8, hash64(u.p, u.n), false))
        return CDB_NOTFOUND;
    iter *it = table_iter(t);
    it->ops->seek(it, lookup);
    cdb_status st = it->st;
    if (!st) st = CDB_NOTFOUND;
    if (it->valid && slice_cmp(ikey_user(it->key), u) == 0) {
        *type = (int)(ikey_tag(it->key) & 0xff);
        *val = it->val;
        st = CDB_OK;
    }
    it->ops->free(it);
    return st;
}

static cdb_status find_bounds(table *t) {
    /* Smallest key: first entry. Largest key: last entry of the index. */
    iter *it = table_iter(t);
    it->ops->seek(it, (slice){NULL, 0});
    cdb_status st = it->valid ? CDB_OK : it->st ? it->st : CDB_CORRUPTION;
    if (!st) {
        t->lo_n = it->key.n;
        t->lo = memcpy(xmalloc(it->key.n), it->key.p, it->key.n);
        bcursor c = {0};
        bc_init(&c, t->index);
        if (!c.st) bc_restart(&c, c.nrestart - 1);
        while (c.valid && c.next < c.data_end) bc_next(&c);
        if (c.valid) {
            t->hi_n = c.key.n;
            t->hi = memcpy(xmalloc(c.key.n), c.key.p, c.key.n);
        } else {
            st = CDB_CORRUPTION;
        }
        buf_free(&c.key);
    }
    it->ops->free(it);
    return st;
}

cdb_status table_open(const char *path, uint64_t num, table **out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return CDB_IO;
    struct stat sb;
    if (fstat(fd, &sb) != 0) { close(fd); return CDB_IO; }
    if (sb.st_size < FOOTER) { close(fd); return CDB_CORRUPTION; }
    void *map = mmap(NULL, (size_t)sb.st_size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return CDB_IO;

    table *t = xcalloc(1, sizeof *t);
    t->num = num;
    t->size = (uint64_t)sb.st_size;
    t->map = map;
    t->path = strcpy(xmalloc(strlen(path) + 1), path);
    t->refs = 1;
    const uint8_t *f = t->map + t->size - FOOTER;
    cdb_status st = CDB_CORRUPTION;
    if (get_u64(f + 48) == MAGIC && crc32c(0, f, 40) == get_u32(f + 40)) {
        st = read_block(t, get_u64(f), get_u64(f + 8), &t->filter);
        if (!st && !t->filter.n) st = CDB_CORRUPTION;
        if (!st) st = read_block(t, get_u64(f + 16), get_u64(f + 24), &t->index);
        if (!st) st = find_bounds(t);
    }
    if (st) {
        table_unref(t);
        return st;
    }
    *out = t;
    return CDB_OK;
}

void table_ref(table *t) { t->refs++; }
void table_unref(table *t) {
    if (--t->refs) return;
    munmap((void *)(uintptr_t)t->map, t->size);
    if (t->obsolete) unlink(t->path);
    free(t->lo);
    free(t->hi);
    free(t->path);
    free(t);
}
