/* Opening and recovery, the group-commit write path, and point reads. */
#include "db.h"
#include "wal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- batches ---- */

cdb_batch *cdb_batch_new(void) {
    cdb_batch *b = xcalloc(1, sizeof *b);
    cdb_batch_clear(b);
    return b;
}
void cdb_batch_clear(cdb_batch *b) {
    static const uint8_t zero[BATCH_HDR];
    b->rep.n = 0;
    b->payload = 0;
    buf_append(&b->rep, zero, BATCH_HDR);
}
void cdb_batch_free(cdb_batch *b) {
    if (!b) return;
    buf_free(&b->rep);
    free(b);
}
static cdb_status batch_add(cdb_batch *b, int type, slice k, slice v) {
    const size_t max = (size_t)1 << 30;
    if ((!k.p && k.n) || (!v.p && v.n) || k.n > max || v.n > max || b->rep.n + k.n + v.n > max)
        return CDB_INVALID;
    uint8_t t = (uint8_t)type;
    buf_append(&b->rep, &t, 1);
    buf_varint(&b->rep, k.n);
    buf_append(&b->rep, k.p, k.n);
    if (type == T_PUT) {
        buf_varint(&b->rep, v.n);
        buf_append(&b->rep, v.p, v.n);
    }
    put_u32(b->rep.p + 8, get_u32(b->rep.p + 8) + 1);
    b->payload += k.n + v.n;
    return CDB_OK;
}
cdb_status cdb_batch_put(cdb_batch *b, const void *k, size_t kn, const void *v, size_t vn) {
    return batch_add(b, T_PUT, (slice){k, kn}, (slice){v, vn});
}
cdb_status cdb_batch_delete(cdb_batch *b, const void *k, size_t kn) {
    return batch_add(b, T_DEL, (slice){k, kn}, (slice){0});
}

/* Apply an encoded batch. Used for live writes and for recovery alike, so the
 * two cannot disagree about what a log record means. */
static cdb_status batch_apply(slice rep, memtable *m, uint64_t *last_seq) {
    if (rep.n < BATCH_HDR) return CDB_CORRUPTION;
    uint64_t seq = get_u64(rep.p);
    uint32_t left = get_u32(rep.p + 8);
    const uint8_t *p = rep.p + BATCH_HDR, *end = rep.p + rep.n;
    for (; left; left--, seq++) {
        if (p == end) return CDB_CORRUPTION;
        int type = *p++;
        uint64_t n;
        slice k, v = {0};
        if (type > T_PUT || !(p = get_varint(p, end, &n)) || n > (size_t)(end - p))
            return CDB_CORRUPTION;
        k = (slice){p, n};
        p += n;
        if (type == T_PUT) {
            if (!(p = get_varint(p, end, &n)) || n > (size_t)(end - p)) return CDB_CORRUPTION;
            v = (slice){p, n};
            p += n;
        }
        mem_add(m, seq, type, k, v);
    }
    if (p != end) return CDB_CORRUPTION;
    if (seq - 1 > *last_seq) *last_seq = seq - 1;
    return CDB_OK;
}

/* ---- opening ---- */

static memref *memref_new(void) {
    memref *r = xmalloc(sizeof *r);
    r->m = mem_new();
    r->refs = 1;
    return r;
}

static cdb_status new_log(cdb *db, uint64_t num, int *fd) {
    char *p = db_file(db, num, "wal");
    cdb_status st = wal_create(p, fd);
    /* Without this a synced write could sit in a file with no name. */
    if (!st && (st = sync_dir(db->path))) {
        close(*fd);
        unlink(p);
        *fd = -1;
    }
    free(p);
    return st;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* Collect live logs in order; delete files left behind by a crash. */
static cdb_status scan_dir(cdb *db, const version *v, bool fresh, uint64_t **logs, size_t *n) {
    DIR *d = opendir(db->path);
    if (!d) return CDB_IO;
    cdb_status st = CDB_OK;
    for (struct dirent *e; (e = readdir(d));) {
        char *ext;
        uint64_t num = strtoull(e->d_name, &ext, 10);
        bool numbered = ext != e->d_name;
        bool wal = numbered && strcmp(ext, ".wal") == 0;
        bool sst = numbered && strcmp(ext, ".sst") == 0;
        if (!wal && !sst) continue;
        if (sst && fresh) {
            /* Tables but no manifest: the manifest was lost. Refuse to open
             * rather than treat every table as garbage and delete it. */
            st = CDB_CORRUPTION;
            break;
        }
        if (num >= db->next_file) db->next_file = num + 1;
        if (wal && num >= db->log_num) {
            *logs = xrealloc(*logs, (*n + 1) * sizeof **logs);
            (*logs)[(*n)++] = num;
            continue;
        }
        bool live = false;
        for (int l = 0; sst && l < LEVELS; l++)
            for (int i = 0; i < v->n[l]; i++) live |= v->files[l][i]->num == num;
        if (!live) unlinkat(dirfd(d), e->d_name, 0);
    }
    closedir(d);
    if (*n) qsort(*logs, *n, sizeof **logs, cmp_u64);
    return st;
}

static cdb_status replay_record(void *arg, slice rec) {
    cdb *db = arg;
    return batch_apply(rec, db->mem->m, &db->last_seq);
}

/*
 * Recovery: load the manifest, replay newer logs into a memtable, write that
 * out as a table, then commit a manifest pointing at a fresh log. Each step
 * leaves the previous state intact until the manifest rename, so crashing
 * during recovery just means recovering again.
 */
static cdb_status recover(cdb *db) {
    version *v;
    uint64_t *logs = NULL;
    size_t n = 0;
    cdb_status st = manifest_read(db, &v);
    db->cur = v;
    bool fresh = st == CDB_NOTFOUND;
    if (st && !fresh) return st;
    st = scan_dir(db, v, fresh, &logs, &n);

    for (size_t i = 0; !st && i < n; i++) {
        char *p = db_file(db, logs[i], "wal");
        st = wal_replay(p, i == n - 1, replay_record, db);
        free(p);
    }
    if (!st && !mem_empty(db->mem->m)) {
        table *t;
        st = write_mem_table(db, db->mem->m, db->next_file++, &t);
        if (!st) {
            version_insert(v, 0, t);
            memref_unref(db->mem);
            db->mem = memref_new();
        }
    }
    if (!st) {
        db->log_num = db->next_file++;
        st = new_log(db, db->log_num, &db->wal_fd);
    }
    if (!st) st = manifest_write(db, v, db->log_num, db->next_file, db->last_seq);
    for (size_t i = 0; !st && i < n; i++) {
        char *p = db_file(db, logs[i], "wal");
        unlink(p);
        free(p);
    }
    free(logs);
    return st;
}

static void db_free(cdb *db) {
    if (db->wal_fd >= 0) close(db->wal_fd);
    if (db->lock_fd >= 0) close(db->lock_fd); /* drops the lock */
    memref_unref(db->mem);
    memref_unref(db->imm);
    version_unref(db->cur);
    for (int i = 0; i < LEVELS; i++) buf_free(&db->cursor[i]);
    buf_free(&db->wal_scratch);
    buf_free(&db->group);
    pthread_mutex_destroy(&db->mu);
    pthread_cond_destroy(&db->bg_cv);
    pthread_cond_destroy(&db->done_cv);
    free(db->path);
    free(db);
}

cdb_status cdb_open(const char *path, const cdb_options *opts, cdb **out) {
    *out = NULL;
    if (!path || !*path) return CDB_INVALID;
    if (mkdir(path, 0755) != 0 && errno != EEXIST) return CDB_IO;
    cdb *db = xcalloc(1, sizeof *db);
    if (opts) db->opt = *opts;
    if (!db->opt.memtable_bytes) db->opt.memtable_bytes = 4 << 20;
    if (!db->opt.table_bytes) db->opt.table_bytes = 2 << 20;
    if (!db->opt.level1_bytes) db->opt.level1_bytes = 10 << 20;
    db->path = strcpy(xmalloc(strlen(path) + 1), path);
    db->wal_fd = -1;
    db->next_file = 1;
    db->mem = memref_new();
    db->snaps.prev = db->snaps.next = &db->snaps;
    pthread_mutex_init(&db->mu, NULL);
    pthread_cond_init(&db->bg_cv, NULL);
    pthread_cond_init(&db->done_cv, NULL);

    size_t n = strlen(path) + 6;
    char *lock = xmalloc(n);
    memcpy(lock, path, n - 6);
    memcpy(lock + n - 6, "/LOCK", 6);
    db->lock_fd = open(lock, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    free(lock);
    cdb_status st = CDB_OK;
    if (db->lock_fd < 0) st = CDB_IO;
    else if (flock(db->lock_fd, LOCK_EX | LOCK_NB) != 0) st = CDB_BUSY;
    if (!st) st = recover(db);
    if (!st && pthread_create(&db->bg, NULL, bg_main, db) != 0) st = CDB_IO;
    if (st) {
        db_free(db);
        return st;
    }
    *out = db;
    return CDB_OK;
}

void cdb_close(cdb *db) {
    if (!db) return;
    pthread_mutex_lock(&db->mu);
    db->closing = true;
    pthread_cond_signal(&db->bg_cv);
    pthread_mutex_unlock(&db->mu);
    pthread_join(db->bg, NULL);
    /* Unflushed data stays in the log and is replayed on the next open. */
    sync_fd(db->wal_fd, db->opt.full_fsync);
    db_free(db);
}

/* ---- writing ---- */

/* Head writer only, lock held. Ensures the memtable can take more data,
 * rotating it (and its log) if it is full or if `force` is set. */
static cdb_status make_room(cdb *db, bool force) {
    for (;;) {
        if (db->bg_err) return db->bg_err;
        if (force ? mem_empty(db->mem->m) : mem_bytes(db->mem->m) < db->opt.memtable_bytes)
            return CDB_OK;
        if (db->imm || db->cur->n[0] >= L0_STALL) {
            /* Backpressure: writers outran the disk. */
            db->stats.stalls++;
            pthread_cond_wait(&db->done_cv, &db->mu);
            continue;
        }
        /* Sync the old log first: recovery relies on every log but the newest
         * being complete. */
        cdb_status st = sync_fd(db->wal_fd, db->opt.full_fsync);
        uint64_t num = db->next_file++;
        int fd = -1;
        if (!st) st = new_log(db, num, &fd);
        if (st) return db->bg_err = st;
        close(db->wal_fd);
        db->wal_fd = fd;
        db->imm_log = db->log_num;
        db->log_num = num;
        db->imm = db->mem;
        atomic_store(&db->has_imm, true);
        db->mem = memref_new();
        pthread_cond_signal(&db->bg_cv);
        return CDB_OK;
    }
}

/*
 * Group commit. Writers queue up; the one at the head commits its own batch
 * plus those queued behind it as a single log record with a single fsync, then
 * wakes them with the result. Under contention the cost of a sync is shared.
 */
static cdb_status commit(cdb *db, cdb_batch *batch, bool sync) {
    writer w = {.batch = batch, .sync = sync};
    pthread_cond_init(&w.cv, NULL);
    pthread_mutex_lock(&db->mu);
    if (db->wq_tail) db->wq_tail->next = &w;
    else db->wq_head = &w;
    db->wq_tail = &w;
    while (!w.done && db->wq_head != &w) pthread_cond_wait(&w.cv, &db->mu);
    if (w.done) {
        pthread_mutex_unlock(&db->mu);
        pthread_cond_destroy(&w.cv);
        return w.st;
    }

    cdb_status st = make_room(db, batch == NULL);
    writer *last = &w;
    if (!st && batch) {
        uint32_t count = get_u32(batch->rep.p + 8), writers = 1;
        uint64_t bytes = batch->payload;
        db->group.n = 0;
        buf_append(&db->group, batch->rep.p, batch->rep.n);
        for (writer *o = w.next; o && o->batch; o = o->next) {
            /* Do not make a non-sync leader pay for someone else's sync, and
             * cap the group so small writes keep low latency. */
            if ((o->sync && !sync) || db->group.n + o->batch->rep.n > (1 << 20)) break;
            buf_append(&db->group, o->batch->rep.p + BATCH_HDR, o->batch->rep.n - BATCH_HDR);
            count += get_u32(o->batch->rep.p + 8);
            bytes += o->batch->payload;
            writers++;
            last = o;
        }
        put_u64(db->group.p, db->last_seq + 1);
        put_u32(db->group.p + 8, count);
        slice rec = {db->group.p, db->group.n};
        memtable *m = db->mem->m;
        uint64_t seq = db->last_seq;

        /* Being at the head of the queue is what grants exclusive use of the
         * log and of memtable writes, so the I/O can happen unlocked. */
        pthread_mutex_unlock(&db->mu);
        st = wal_append(db->wal_fd, &db->wal_scratch, rec);
        if (!st && sync) st = sync_fd(db->wal_fd, db->opt.full_fsync);
        if (!st) st = batch_apply(rec, m, &seq);
        pthread_mutex_lock(&db->mu);

        if (st) {
            db->bg_err = st; /* the log's tail is now in an unknown state */
        } else {
            db->last_seq = seq; /* readers see the whole group at once */
            db->stats.user_bytes += bytes;
            db->stats.writes += writers;
            db->stats.write_groups++;
            db->stats.wal_syncs += sync;
            atomic_fetch_add(&db->written, rec.n + 8);
        }
    }

    for (writer *o = db->wq_head;;) {
        writer *next = o->next; /* o may vanish once done is set */
        bool end = o == last;
        db->wq_head = next;
        if (o != &w) {
            o->st = st;
            o->done = true;
            pthread_cond_signal(&o->cv);
        }
        if (end) break;
        o = next;
    }
    if (db->wq_head) pthread_cond_signal(&db->wq_head->cv);
    else db->wq_tail = NULL;
    pthread_mutex_unlock(&db->mu);
    pthread_cond_destroy(&w.cv);
    return st;
}

cdb_status cdb_write(cdb *db, cdb_batch *b, bool sync) {
    if (!db || !b) return CDB_INVALID;
    if (get_u32(b->rep.p + 8) == 0) return CDB_OK;
    return commit(db, b, sync);
}
static cdb_status write_one(cdb *db, int type, slice k, slice v, bool sync) {
    cdb_batch b = {0};
    cdb_batch_clear(&b);
    cdb_status st = batch_add(&b, type, k, v);
    if (!st) st = commit(db, &b, sync);
    buf_free(&b.rep);
    return st;
}
cdb_status cdb_put(cdb *db, const void *k, size_t kn, const void *v, size_t vn, bool sync) {
    return write_one(db, T_PUT, (slice){k, kn}, (slice){v, vn}, sync);
}
cdb_status cdb_delete(cdb *db, const void *k, size_t kn, bool sync) {
    return write_one(db, T_DEL, (slice){k, kn}, (slice){0}, sync);
}

cdb_status cdb_flush(cdb *db) {
    cdb_status st = commit(db, NULL, false);
    pthread_mutex_lock(&db->mu);
    while (!st && db->imm && !(st = db->bg_err)) pthread_cond_wait(&db->done_cv, &db->mu);
    pthread_mutex_unlock(&db->mu);
    return st;
}

cdb_status cdb_compact_all(cdb *db) {
    cdb_status st = cdb_flush(db);
    if (st) return st;
    pthread_mutex_lock(&db->mu);
    db->manual = true;
    pthread_cond_signal(&db->bg_cv);
    while (db->manual && !db->bg_err) pthread_cond_wait(&db->done_cv, &db->mu);
    st = db->bg_err;
    pthread_mutex_unlock(&db->mu);
    return st;
}

/* ---- reading ---- */

static cdb_status search_tables(const version *v, slice lookup, int *type, slice *val) {
    slice u = ikey_user(lookup);
    for (int i = 0; i < v->n[0]; i++) { /* newest first */
        const table *t = v->files[0][i];
        if (slice_cmp(u, ikey_user(table_lo(t))) < 0 || slice_cmp(u, ikey_user(table_hi(t))) > 0)
            continue;
        cdb_status st = table_get(t, lookup, type, val);
        if (st != CDB_NOTFOUND) return st;
    }
    for (int l = 1; l < LEVELS; l++) {
        int lo = 0, hi = v->n[l];
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            if (slice_cmp(ikey_user(table_hi(v->files[l][mid])), u) < 0) lo = mid + 1;
            else hi = mid;
        }
        if (lo == v->n[l] || slice_cmp(u, ikey_user(table_lo(v->files[l][lo]))) < 0) continue;
        cdb_status st = table_get(v->files[l][lo], lookup, type, val);
        if (st != CDB_NOTFOUND) return st;
    }
    return CDB_NOTFOUND;
}

cdb_status cdb_get(cdb *db, const cdb_snapshot *snap, const void *k, size_t kn, void **val,
                   size_t *vn) {
    if (!db || (!k && kn) || !val || !vn) return CDB_INVALID;
    *val = NULL;
    *vn = 0;
    /* The lock is held only long enough to pin a consistent set of sources. */
    pthread_mutex_lock(&db->mu);
    uint64_t seq = snap ? snap->seq : db->last_seq;
    memref *mem = db->mem, *imm = db->imm;
    version *v = db->cur;
    mem->refs++;
    if (imm) imm->refs++;
    v->refs++;
    pthread_mutex_unlock(&db->mu);

    buf key = {0};
    ikey_build(&key, (slice){k, kn}, make_tag(seq, T_PUT));
    slice lookup = {key.p, key.n}, found = {0};
    int type = T_DEL;
    cdb_status st = CDB_OK;
    if (!mem_get(mem->m, lookup, &type, &found) &&
        !(imm && mem_get(imm->m, lookup, &type, &found)))
        st = search_tables(v, lookup, &type, &found);
    if (!st && type == T_DEL) st = CDB_NOTFOUND;
    if (!st) {
        *val = xmalloc(found.n);
        if (found.n) memcpy(*val, found.p, found.n);
        *vn = found.n;
    }
    buf_free(&key);

    pthread_mutex_lock(&db->mu);
    memref_unref(mem);
    memref_unref(imm);
    version_unref(v);
    pthread_mutex_unlock(&db->mu);
    return st;
}

cdb_snapshot *cdb_snapshot_get(cdb *db) {
    cdb_snapshot *s = xmalloc(sizeof *s);
    pthread_mutex_lock(&db->mu);
    s->seq = db->last_seq;
    s->next = &db->snaps; /* newest at the tail keeps the list sorted */
    s->prev = db->snaps.prev;
    s->prev->next = s->next->prev = s;
    pthread_mutex_unlock(&db->mu);
    return s;
}
void cdb_snapshot_release(cdb *db, cdb_snapshot *s) {
    if (!s) return;
    pthread_mutex_lock(&db->mu);
    s->prev->next = s->next;
    s->next->prev = s->prev;
    pthread_mutex_unlock(&db->mu);
    free(s);
}

void cdb_get_stats(cdb *db, cdb_stats *out) {
    pthread_mutex_lock(&db->mu);
    *out = db->stats;
    for (int l = 0; l < LEVELS; l++) {
        out->files[l] = db->cur->n[l];
        out->bytes[l] = level_bytes(db->cur, l);
    }
    out->written_bytes = atomic_load(&db->written);
    pthread_mutex_unlock(&db->mu);
}
