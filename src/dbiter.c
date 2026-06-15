/* User-facing iterator: merges every source, hides old versions, tombstones
 * and anything newer than its snapshot. */
#include "db.h"

#include <stdlib.h>

struct cdb_iter {
    cdb *db;
    uint64_t seq;
    memref *mem, *imm;
    version *v;
    iter *it;
    buf key; /* current user key, also "skip everything equal to this" */
    slice val;
    bool valid;
};

cdb_iter *cdb_iter_new(cdb *db, const cdb_snapshot *snap) {
    cdb_iter *c = xcalloc(1, sizeof *c);
    c->db = db;
    pthread_mutex_lock(&db->mu);
    c->seq = snap ? snap->seq : db->last_seq;
    (c->mem = db->mem)->refs++;
    if ((c->imm = db->imm)) c->imm->refs++;
    (c->v = db->cur)->refs++;
    pthread_mutex_unlock(&db->mu);

    iter **kids = xmalloc((size_t)(c->v->n[0] + LEVELS + 2) * sizeof *kids);
    int n = 0;
    kids[n++] = mem_iter(c->mem->m);
    if (c->imm) kids[n++] = mem_iter(c->imm->m);
    for (int i = 0; i < c->v->n[0]; i++) kids[n++] = table_iter(c->v->files[0][i]);
    for (int l = 1; l < LEVELS; l++)
        if (c->v->n[l]) kids[n++] = level_iter(c->v->files[l], c->v->n[l]);
    c->it = merge_iter(kids, n);
    free(kids);
    return c;
}

/* Advance to the newest visible version of the next live key. If skip is set,
 * entries for c->key are passed over. */
static void settle(cdb_iter *c, bool skip) {
    iter *it = c->it;
    c->valid = false;
    for (; it->valid; it->ops->next(it)) {
        uint64_t tag = ikey_tag(it->key);
        slice u = ikey_user(it->key);
        if (tag >> 8 > c->seq) continue;
        if (skip && slice_cmp(u, (slice){c->key.p, c->key.n}) == 0) continue;
        c->key.n = 0;
        buf_append(&c->key, u.p, u.n);
        skip = true;
        if ((tag & 0xff) == T_DEL) continue;
        c->val = it->val;
        c->valid = true;
        return;
    }
}

void cdb_iter_first(cdb_iter *c) {
    c->it->ops->seek(c->it, (slice){NULL, 0});
    settle(c, false);
}
void cdb_iter_seek(cdb_iter *c, const void *k, size_t n) {
    buf t = {0};
    ikey_build(&t, (slice){k, n}, make_tag(c->seq, T_PUT));
    c->it->ops->seek(c->it, (slice){t.p, t.n});
    buf_free(&t);
    settle(c, false);
}
void cdb_iter_next(cdb_iter *c) {
    if (!c->valid) return;
    c->it->ops->next(c->it);
    settle(c, true);
}
bool cdb_iter_valid(const cdb_iter *c) { return c->valid; }
cdb_status cdb_iter_status(const cdb_iter *c) { return c->it->st; }
const void *cdb_iter_key(const cdb_iter *c, size_t *n) {
    *n = c->key.n;
    return c->key.p;
}
const void *cdb_iter_value(const cdb_iter *c, size_t *n) {
    *n = c->val.n;
    return c->val.p;
}
void cdb_iter_free(cdb_iter *c) {
    if (!c) return;
    c->it->ops->free(c->it);
    pthread_mutex_lock(&c->db->mu);
    memref_unref(c->mem);
    memref_unref(c->imm);
    version_unref(c->v);
    pthread_mutex_unlock(&c->db->mu);
    buf_free(&c->key);
    free(c);
}
