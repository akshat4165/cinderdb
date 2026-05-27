/* Background work: flushing memtables and leveled compaction. */
#include "db.h"

#include <stdlib.h>
#include <unistd.h>

/* Turn a finished build into an open table, deleting the file on failure. */
static cdb_status finish_table(cdb *db, tbuilder *b, uint64_t num, table **out) {
    char *path = db_file(db, num, "sst");
    cdb_status st = tb_finish(b, db->opt.full_fsync);
    if (!st) st = table_open(path, num, out);
    if (st) unlink(path);
    else atomic_fetch_add(&db->written, (*out)->size);
    free(path);
    return st;
}

cdb_status write_mem_table(cdb *db, const memtable *m, uint64_t num, table **out) {
    char *path = db_file(db, num, "sst");
    tbuilder *b = NULL;
    cdb_status st = tb_new(path, &b);
    iter *it = mem_iter(m);
    for (it->ops->seek(it, (slice){NULL, 0}); !st && it->valid; it->ops->next(it))
        st = tb_add(b, it->key, it->val);
    it->ops->free(it);
    if (!st) st = finish_table(db, b, num, out);
    else unlink(path);
    tb_free(b);
    free(path);
    return st;
}

/* Persist and publish a new version. Called with the lock held; releases it
 * for the disk write. Only the background thread installs versions, so db->cur
 * cannot change underneath. Adopts v. */
static cdb_status commit_version(cdb *db, version *v, uint64_t log_num) {
    uint64_t next = db->next_file, seq = db->last_seq;
    pthread_mutex_unlock(&db->mu);
    cdb_status st = manifest_write(db, v, log_num, next, seq);
    pthread_mutex_lock(&db->mu);
    if (st) {
        version_unref(v);
        db->bg_err = st;
    } else {
        db_install(db, v);
    }
    return st;
}

/* Lock held on entry and exit. */
static void flush_imm(cdb *db) {
    uint64_t num = db->next_file++;
    /* While imm exists the memtable cannot rotate again, so log_num is the log
     * of the active memtable; everything older is covered by the new table. */
    uint64_t log_num = db->log_num;
    memref *imm = db->imm;
    pthread_mutex_unlock(&db->mu);
    table *t = NULL;
    cdb_status st = write_mem_table(db, imm->m, num, &t);
    pthread_mutex_lock(&db->mu);
    if (st) {
        db->bg_err = st;
        return;
    }
    version *v = version_clone(db->cur);
    version_insert(v, 0, t);
    if (commit_version(db, v, log_num)) return;
    db->imm = NULL;
    atomic_store(&db->has_imm, false);
    memref_unref(imm);
    db->stats.flushes++;
    pthread_cond_broadcast(&db->done_cv);
    char *old = db_file(db, db->imm_log, "wal"); /* now covered by the table */
    unlink(old);
    free(old);
}

typedef struct {
    int level;       /* merging level -> level + 1 */
    table **in[2];
    int n[2];
} compaction;

static uint64_t level_limit(const cdb *db, int l) {
    uint64_t lim = db->opt.level1_bytes;
    while (l-- > 1) lim *= 10;
    return lim;
}

static int pick_level(const cdb *db) {
    double best = 1.0;
    int level = -1;
    for (int l = 0; l < LEVELS - 1; l++) {
        double s = l == 0 ? (double)db->cur->n[0] / L0_COMPACT
                          : (double)level_bytes(db->cur, l) / (double)level_limit(db, l);
        if (s >= best && (level < 0 || s > best)) { best = s; level = l; }
    }
    return level;
}

/* Choose inputs. whole: take every file in the level (level 0 always does). */
static void pick_inputs(cdb *db, int l, bool whole, compaction *c) {
    const version *v = db->cur;
    c->level = l;
    int first = 0, count = v->n[l];
    if (l > 0 && !whole) {
        const buf *cur = &db->cursor[l];
        while (cur->n && first < v->n[l] &&
               ikey_cmp(table_hi(v->files[l][first]), (slice){cur->p, cur->n}) <= 0)
            first++;
        if (first == v->n[l]) first = 0;
        count = 1;
    }
    c->in[0] = xmalloc((size_t)count * sizeof(table *));
    c->n[0] = count;
    slice lo = {0}, hi = {0};
    for (int i = 0; i < count; i++) {
        table *t = c->in[0][i] = v->files[l][first + i];
        slice a = ikey_user(table_lo(t)), b = ikey_user(table_hi(t));
        if (i == 0 || slice_cmp(a, lo) < 0) lo = a;
        if (i == 0 || slice_cmp(b, hi) > 0) hi = b;
    }
    c->in[1] = xmalloc((size_t)(v->n[l + 1] + 1) * sizeof(table *));
    c->n[1] = 0;
    for (int i = 0; i < v->n[l + 1]; i++) {
        table *t = v->files[l + 1][i];
        if (slice_cmp(ikey_user(table_hi(t)), lo) >= 0 && slice_cmp(ikey_user(table_lo(t)), hi) <= 0)
            c->in[1][c->n[1]++] = t;
    }
}

/* May any level below the output still hold this key? If not, a tombstone has
 * nothing left to hide and can be dropped. */
static bool key_below(const version *v, int out_level, slice user) {
    for (int l = out_level + 1; l < LEVELS; l++) {
        int lo = 0, hi = v->n[l];
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            if (slice_cmp(ikey_user(table_hi(v->files[l][mid])), user) < 0) lo = mid + 1;
            else hi = mid;
        }
        if (lo < v->n[l] && slice_cmp(ikey_user(table_lo(v->files[l][lo])), user) <= 0) return true;
    }
    return false;
}

static bool contains(const compaction *c, const table *t) {
    for (int w = 0; w < 2; w++)
        for (int i = 0; i < c->n[w]; i++)
            if (c->in[w][i] == t) return true;
    return false;
}

/* Merge the inputs into new tables. Runs without the lock, retaking it only to
 * allocate file numbers and to flush a memtable that fills up meanwhile. */
static cdb_status merge_inputs(cdb *db, compaction *c, const version *base, uint64_t oldest_snap,
                               table ***out, int *nout) {
    int nk = 0;
    iter **kids = xmalloc((size_t)(c->n[0] + 1) * sizeof *kids);
    if (c->level == 0) for (int i = 0; i < c->n[0]; i++) kids[nk++] = table_iter(c->in[0][i]);
    else kids[nk++] = level_iter(c->in[0], c->n[0]);
    kids[nk++] = level_iter(c->in[1], c->n[1]);
    iter *it = merge_iter(kids, nk);
    free(kids);

    tbuilder *b = NULL;
    uint64_t num = 0, newer = UINT64_MAX; /* sequence of the next-newer version */
    buf user = {0};
    bool have = false;
    cdb_status st = CDB_OK;

    for (it->ops->seek(it, (slice){NULL, 0}); it->valid && !st; it->ops->next(it)) {
        if (atomic_load_explicit(&db->has_imm, memory_order_relaxed)) {
            pthread_mutex_lock(&db->mu);
            if (db->imm && !db->bg_err) flush_imm(db);
            st = db->bg_err;
            pthread_mutex_unlock(&db->mu);
            if (st) break;
        }
        slice u = ikey_user(it->key);
        uint64_t tag = ikey_tag(it->key), seq = tag >> 8;
        if (!have || slice_cmp(u, (slice){user.p, user.n}) != 0) {
            have = true;
            user.n = 0;
            buf_append(&user, u.p, u.n);
            newer = UINT64_MAX;
            /* Split outputs only between user keys, preserving the "one table
             * per level holds a key" invariant that point reads rely on. */
            if (b && tb_size(b) >= db->opt.table_bytes) {
                table *t;
                st = finish_table(db, b, num, &t);
                tb_free(b);
                b = NULL;
                if (st) break;
                (*out)[(*nout)++] = t;
            }
        }
        /* Every snapshot that can see this version sees a newer one instead. */
        bool drop = newer <= oldest_snap;
        if ((tag & 0xff) == T_DEL && seq <= oldest_snap && !key_below(base, c->level + 1, u))
            drop = true;
        newer = seq;
        if (drop) continue;
        if (!b) {
            pthread_mutex_lock(&db->mu);
            num = db->next_file++;
            pthread_mutex_unlock(&db->mu);
            *out = xrealloc(*out, ((size_t)*nout + 1) * sizeof **out);
            char *path = db_file(db, num, "sst");
            st = tb_new(path, &b);
            free(path);
            if (st) break;
        }
        st = tb_add(b, it->key, it->val);
    }
    if (!st) st = it->st;
    if (b) {
        table *t;
        if (!st && !(st = finish_table(db, b, num, &t))) (*out)[(*nout)++] = t;
        tb_free(b);
    }
    it->ops->free(it);
    buf_free(&user);
    return st;
}

/* Lock held on entry and exit. */
static void compact(cdb *db, int level, bool whole) {
    compaction c;
    pick_inputs(db, level, whole, &c);
    version *base = db->cur;
    base->refs++; /* pins the inputs */
    uint64_t snap = db->snaps.next != &db->snaps ? db->snaps.next->seq : db->last_seq;

    if (level > 0) {
        table *t = c.in[0][c.n[0] - 1];
        db->cursor[level].n = 0;
        buf_append(&db->cursor[level], t->hi, t->hi_n);
    }

    table **out = NULL;
    int nout = 0;
    cdb_status st = CDB_OK;
    bool move = level > 0 && c.n[1] == 0; /* nothing to merge with: relink */
    if (move) {
        out = xmalloc((size_t)c.n[0] * sizeof *out);
        for (nout = 0; nout < c.n[0]; nout++) table_ref(out[nout] = c.in[0][nout]);
    } else {
        pthread_mutex_unlock(&db->mu);
        st = merge_inputs(db, &c, base, snap, &out, &nout);
        pthread_mutex_lock(&db->mu);
    }

    if (st) {
        db->bg_err = st;
        for (int i = 0; i < nout; i++) {
            out[i]->obsolete = true;
            table_unref(out[i]);
        }
    } else {
        /* Rebuild from the current version, not base: level 0 may have gained
         * tables from flushes that ran during the merge. */
        version *v = version_clone(NULL);
        for (int l = 0; l < LEVELS; l++)
            for (int i = 0; i < db->cur->n[l]; i++) {
                table *t = db->cur->files[l][i];
                if (contains(&c, t)) continue;
                table_ref(t);
                version_insert(v, l, t);
            }
        for (int i = 0; i < nout; i++) version_insert(v, level + 1, out[i]);
        if (!commit_version(db, v, db->imm ? db->imm_log : db->log_num)) {
            db->stats.compactions++;
            for (int w = 0; w < 2 && !move; w++)
                for (int i = 0; i < c.n[w]; i++) c.in[w][i]->obsolete = true;
        }
    }
    version_unref(base);
    free(out);
    free(c.in[0]);
    free(c.in[1]);
    pthread_cond_broadcast(&db->done_cv);
}

void *bg_main(void *arg) {
    cdb *db = arg;
    pthread_mutex_lock(&db->mu);
    for (;;) {
        int level = -1;
        while (!db->closing &&
               (db->bg_err || (!db->imm && !db->manual && (level = pick_level(db)) < 0))) {
            db->bg_busy = false;
            pthread_cond_broadcast(&db->done_cv);
            pthread_cond_wait(&db->bg_cv, &db->mu);
        }
        if (db->closing) break;
        db->bg_busy = true;
        if (db->imm) {
            flush_imm(db);
        } else if (db->manual) {
            for (int l = 0; l < LEVELS - 1 && !db->bg_err && !db->closing; l++) {
                bool deeper = false;
                for (int d = l + 1; d < LEVELS; d++) deeper |= db->cur->n[d] > 0;
                if (db->cur->n[l] && (l == 0 || deeper)) compact(db, l, true);
            }
            db->manual = false;
        } else {
            compact(db, level, false);
        }
    }
    db->bg_busy = false;
    pthread_cond_broadcast(&db->done_cv);
    pthread_mutex_unlock(&db->mu);
    return NULL;
}
