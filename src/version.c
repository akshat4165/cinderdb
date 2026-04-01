/* Versions, the manifest that persists them, and level/merge iterators. */
#include "db.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

char *db_file(const cdb *db, uint64_t num, const char *ext) {
    size_t n = strlen(db->path) + 40;
    char *s = xmalloc(n);
    snprintf(s, n, "%s/%06llu.%s", db->path, (unsigned long long)num, ext);
    return s;
}

version *version_clone(const version *v) {
    version *c = xcalloc(1, sizeof *c);
    c->refs = 1;
    for (int l = 0; v && l < LEVELS; l++) {
        c->n[l] = v->n[l];
        if (!v->n[l]) continue;
        c->files[l] = xmalloc((size_t)v->n[l] * sizeof(table *));
        for (int i = 0; i < v->n[l]; i++) table_ref(c->files[l][i] = v->files[l][i]);
    }
    return c;
}

void version_insert(version *v, int l, table *t) {
    v->files[l] = xrealloc(v->files[l], ((size_t)v->n[l] + 1) * sizeof(table *));
    int i = 0;
    if (l == 0) while (i < v->n[0] && v->files[0][i]->num > t->num) i++;
    else while (i < v->n[l] && ikey_cmp(table_lo(v->files[l][i]), table_lo(t)) < 0) i++;
    memmove(v->files[l] + i + 1, v->files[l] + i, (size_t)(v->n[l] - i) * sizeof(table *));
    v->files[l][i] = t;
    v->n[l]++;
}

void version_unref(version *v) {
    if (!v || --v->refs) return;
    for (int l = 0; l < LEVELS; l++) {
        for (int i = 0; i < v->n[l]; i++) table_unref(v->files[l][i]);
        free(v->files[l]);
    }
    free(v);
}

void memref_unref(memref *r) {
    if (!r || --r->refs) return;
    mem_free(r->m);
    free(r);
}

void db_install(cdb *db, version *v) {
    version *old = db->cur;
    db->cur = v;
    version_unref(old);
}

uint64_t level_bytes(const version *v, int l) {
    uint64_t s = 0;
    for (int i = 0; i < v->n[l]; i++) s += v->files[l][i]->size;
    return s;
}

/* ---- manifest ----
 * "CDBM" | log_num | next_file | last_seq | count | (level, num)... | crc
 * It is rewritten whole and swapped in with rename(), which is atomic, so a
 * crash leaves either the old state or the new one. */

static char *manifest_path(const cdb *db, const char *suffix) {
    size_t n = strlen(db->path) + 24;
    char *s = xmalloc(n);
    snprintf(s, n, "%s/MANIFEST%s", db->path, suffix);
    return s;
}

cdb_status manifest_write(const cdb *db, const version *v, uint64_t log_num, uint64_t next_file,
                          uint64_t last_seq) {
    buf b = {0};
    uint32_t count = 0;
    for (int l = 0; l < LEVELS; l++) count += (uint32_t)v->n[l];
    buf_append(&b, "CDBM", 4);
    buf_u64(&b, log_num);
    buf_u64(&b, next_file);
    buf_u64(&b, last_seq);
    buf_u32(&b, count);
    for (int l = 0; l < LEVELS; l++)
        for (int i = 0; i < v->n[l]; i++) {
            buf_u32(&b, (uint32_t)l);
            buf_u64(&b, v->files[l][i]->num);
        }
    buf_u32(&b, crc32c(0, b.p, b.n));

    char *tmp = manifest_path(db, ".tmp"), *dst = manifest_path(db, "");
    int fd = open(tmp, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    cdb_status st = fd < 0 ? CDB_IO : write_all(fd, b.p, b.n);
    if (!st) st = sync_fd(fd, db->opt.full_fsync);
    if (fd >= 0 && close(fd) != 0 && !st) st = CDB_IO;
    if (!st && rename(tmp, dst) != 0) st = CDB_IO;
    if (!st) st = sync_dir(db->path);
    free(tmp);
    free(dst);
    buf_free(&b);
    return st;
}

cdb_status manifest_read(cdb *db, version **out) {
    char *path = manifest_path(db, "");
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    free(path);
    *out = version_clone(NULL);
    if (fd < 0) return errno == ENOENT ? CDB_NOTFOUND : CDB_IO;
    buf b = {0};
    ssize_t r;
    do {
        buf_reserve(&b, 4096);
        r = read(fd, b.p + b.n, b.cap - b.n);
        if (r > 0) b.n += (size_t)r;
    } while (r > 0 || (r < 0 && errno == EINTR));
    close(fd);

    cdb_status st = r < 0 ? CDB_IO : CDB_OK;
    if (!st && (b.n < 36 || memcmp(b.p, "CDBM", 4) != 0 ||
                crc32c(0, b.p, b.n - 4) != get_u32(b.p + b.n - 4) ||
                b.n != 36 + (size_t)get_u32(b.p + 28) * 12))
        st = CDB_CORRUPTION;
    if (!st) {
        db->log_num = get_u64(b.p + 4);
        db->next_file = get_u64(b.p + 12);
        db->last_seq = get_u64(b.p + 20);
    }
    for (size_t off = 32; !st && off + 4 < b.n; off += 12) {
        uint32_t level = get_u32(b.p + off);
        uint64_t num = get_u64(b.p + off + 4);
        table *t;
        char *f = db_file(db, num, "sst");
        st = level < LEVELS ? table_open(f, num, &t) : CDB_CORRUPTION;
        /* A table the manifest names must exist. */
        if (st == CDB_IO && access(f, F_OK) != 0) st = CDB_CORRUPTION;
        if (!st) version_insert(*out, (int)level, t);
        free(f);
    }
    buf_free(&b);
    return st;
}

/* ---- iterator over one sorted level: tables end to end ---- */

typedef struct { iter base; table **files; int n, i; iter *cur; } level_it;

static void li_open(level_it *it, int i, slice k) {
    if (it->cur) it->cur->ops->free(it->cur);
    it->cur = NULL;
    it->i = i;
    if (i < it->n) {
        it->cur = table_iter(it->files[i]);
        it->cur->ops->seek(it->cur, k);
    }
}
static void li_settle(level_it *it) {
    while (it->cur && !it->cur->valid && !it->cur->st) li_open(it, it->i + 1, (slice){NULL, 0});
    it->base.st = it->cur ? it->cur->st : CDB_OK;
    it->base.valid = it->cur && it->cur->valid;
    if (it->base.valid) {
        it->base.key = it->cur->key;
        it->base.val = it->cur->val;
    }
}
static void li_seek(iter *b, slice k) {
    level_it *it = (level_it *)b;
    int lo = 0, hi = it->n;
    while (k.p && lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (ikey_cmp(table_hi(it->files[mid]), k) < 0) lo = mid + 1;
        else hi = mid;
    }
    li_open(it, lo, k);
    li_settle(it);
}
static void li_next(iter *b) {
    level_it *it = (level_it *)b;
    it->cur->ops->next(it->cur);
    li_settle(it);
}
static void li_free(iter *b) {
    level_it *it = (level_it *)b;
    if (it->cur) it->cur->ops->free(it->cur);
    free(it);
}
iter *level_iter(table **files, int n) {
    static const iter_ops ops = {li_seek, li_next, li_free};
    level_it *it = xcalloc(1, sizeof *it);
    it->base.ops = &ops;
    it->files = files;
    it->n = n;
    return &it->base;
}

/* ---- k-way merge with a binary heap ---- */

typedef struct { iter base; iter **all, **heap; int n, hn; } merge_it;

static void sift_down(merge_it *it, int i) {
    iter **h = it->heap;
    for (;;) {
        int c = 2 * i + 1;
        if (c >= it->hn) return;
        if (c + 1 < it->hn && ikey_cmp(h[c + 1]->key, h[c]->key) < 0) c++;
        if (ikey_cmp(h[i]->key, h[c]->key) <= 0) return;
        iter *t = h[i];
        h[i] = h[c];
        h[c] = t;
        i = c;
    }
}
static void gi_expose(merge_it *it) {
    it->base.valid = !it->base.st && it->hn > 0;
    if (it->base.valid) {
        it->base.key = it->heap[0]->key;
        it->base.val = it->heap[0]->val;
    }
}
static void gi_seek(iter *b, slice k) {
    merge_it *it = (merge_it *)b;
    it->hn = 0;
    b->st = CDB_OK;
    for (int i = 0; i < it->n; i++) {
        iter *c = it->all[i];
        c->ops->seek(c, k);
        if (c->st) b->st = c->st;
        else if (c->valid) it->heap[it->hn++] = c;
    }
    for (int i = it->hn / 2 - 1; i >= 0; i--) sift_down(it, i);
    gi_expose(it);
}
static void gi_next(iter *b) {
    merge_it *it = (merge_it *)b;
    iter *top = it->heap[0];
    top->ops->next(top);
    /* A child that failed must fail the merge: silently dropping it would
     * make old or deleted data reappear. */
    if (top->st) b->st = top->st;
    if (!top->valid) it->heap[0] = it->heap[--it->hn];
    if (!b->st && it->hn) sift_down(it, 0);
    gi_expose(it);
}
static void gi_free(iter *b) {
    merge_it *it = (merge_it *)b;
    for (int i = 0; i < it->n; i++) it->all[i]->ops->free(it->all[i]);
    free(it->all);
    free(it->heap);
    free(it);
}
iter *merge_iter(iter **kids, int n) {
    static const iter_ops ops = {gi_seek, gi_next, gi_free};
    merge_it *it = xcalloc(1, sizeof *it);
    it->base.ops = &ops;
    it->n = n;
    it->all = xmalloc((size_t)n * sizeof *kids);
    it->heap = xmalloc((size_t)n * sizeof *kids);
    if (n) memcpy(it->all, kids, (size_t)n * sizeof *kids);
    return &it->base;
}
