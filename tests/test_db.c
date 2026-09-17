/* Whole-database tests through the public API. */
#include "test.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/stat.h>

/* Tiny limits so a small workload exercises every level. */
static const cdb_options small = {.memtable_bytes = 96 << 10, .table_bytes = 16 << 10,
                                  .level1_bytes = 64 << 10};

/*
 * Model test: apply random operations to the database and to a plain array,
 * and require identical answers, including through snapshots, full scans,
 * seeks, forced compactions and reopening.
 */
enum { KEYS = 3000, VMAX = 120 };
typedef struct { int len; uint8_t v[VMAX]; } cell; /* len -1: absent */

static size_t key_of(int i, char *b) { return (size_t)snprintf(b, 32, "%x/%05d", i % 16, i); }
static int cmp_keys(const void *a, const void *b) {
    char x[32], y[32];
    key_of(*(const int *)a, x);
    key_of(*(const int *)b, y);
    return strcmp(x, y);
}
static int order[KEYS];

static void check_get(cdb *db, const cdb_snapshot *s, const cell *m, int i) {
    char k[32];
    void *v;
    size_t n;
    cdb_status st = cdb_get(db, s, k, key_of(i, k), &v, &n);
    if (m[i].len < 0) CHECK(st == CDB_NOTFOUND);
    else OK(st);
    if (!st) CHECK((int)n == m[i].len && memcmp(v, m[i].v, n) == 0);
    free(v);
}
static void check_scan(cdb *db, const cdb_snapshot *s, const cell *m, int from) {
    cdb_iter *it = cdb_iter_new(db, s);
    char k[32];
    if (from == 0) cdb_iter_first(it);
    else cdb_iter_seek(it, k, key_of(order[from], k));
    for (int o = from; o < KEYS; o++) {
        int i = order[o];
        if (m[i].len < 0) continue;
        size_t kn = key_of(i, k), n;
        CHECK(cdb_iter_valid(it));
        const void *p = cdb_iter_key(it, &n);
        CHECK(n == kn && memcmp(p, k, n) == 0);
        p = cdb_iter_value(it, &n);
        CHECK((int)n == m[i].len && memcmp(p, m[i].v, n) == 0);
        cdb_iter_next(it);
    }
    CHECK(!cdb_iter_valid(it));
    OK(cdb_iter_status(it));
    cdb_iter_free(it);
}

static void model(void) {
    const char *path = tmpdb("model");
    cell *m = malloc(KEYS * sizeof *m), *sm = malloc(KEYS * sizeof *sm);
    for (int i = 0; i < KEYS; i++) { m[i].len = -1; order[i] = i; }
    qsort(order, KEYS, sizeof *order, cmp_keys);
    uint64_t s = 0xabcdef;
    cdb *db;
    OK(cdb_open(path, &small, &db));
    cdb_snapshot *snap = NULL;
    cdb_batch *b = cdb_batch_new();
    char k[32];
    for (int op = 0; op < 60000; op++) {
        int i = (int)(rnd(&s) % KEYS), r = (int)(rnd(&s) % 1000);
        if (r < 600) {
            m[i].len = (int)(rnd(&s) % VMAX);
            for (int j = 0; j < m[i].len; j++) m[i].v[j] = (uint8_t)rnd(&s);
            OK(cdb_put(db, k, key_of(i, k), m[i].v, (size_t)m[i].len, false));
        } else if (r < 800) {
            m[i].len = -1;
            OK(cdb_delete(db, k, key_of(i, k), false));
        } else if (r < 820) {
            cdb_batch_clear(b);
            for (int j = 0; j < 20; j++) {
                i = (int)(rnd(&s) % KEYS);
                if (j % 3) {
                    m[i].len = 4;
                    memcpy(m[i].v, &j, 4);
                    OK(cdb_batch_put(b, k, key_of(i, k), &j, 4));
                } else {
                    m[i].len = -1;
                    OK(cdb_batch_delete(b, k, key_of(i, k)));
                }
            }
            OK(cdb_write(db, b, false));
        } else if (r < 990) {
            check_get(db, NULL, m, i);
            if (snap) check_get(db, snap, sm, i);
        } else if (r < 996) {
            check_scan(db, NULL, m, (int)(rnd(&s) % KEYS));
            if (snap) check_scan(db, snap, sm, 0);
        } else if (r < 998) {
            if (snap) cdb_snapshot_release(db, snap);
            snap = cdb_snapshot_get(db);
            memcpy(sm, m, KEYS * sizeof *m);
        } else if (rnd(&s) % 4 == 0) {
            OK(cdb_compact_all(db));
        } else if (rnd(&s) % 3 == 0) {
            if (snap) cdb_snapshot_release(db, snap);
            snap = NULL;
            cdb_close(db);
            OK(cdb_open(path, &small, &db));
        }
    }
    check_scan(db, NULL, m, 0);
    cdb_stats st;
    cdb_get_stats(db, &st);
    CHECK(st.files[1] + st.files[2] + st.files[3] > 0);
    if (snap) cdb_snapshot_release(db, snap);
    cdb_batch_free(b);
    cdb_close(db);
    wipe(path);
    free(m);
    free(sm);
}

static void deletes_reclaim_space(void) {
    const char *path = tmpdb("space");
    cdb *db;
    char k[32];
    static uint8_t v[1000];
    OK(cdb_open(path, &small, &db));
    for (int i = 0; i < 2000; i++) OK(cdb_put(db, k, key_of(i, k), v, sizeof v, false));
    for (int i = 0; i < 2000; i++) OK(cdb_delete(db, k, key_of(i, k), false));
    OK(cdb_compact_all(db));
    cdb_stats st;
    cdb_get_stats(db, &st);
    for (int l = 0; l < 7; l++) CHECK(st.bytes[l] == 0);
    cdb_close(db);
    wipe(path);
}

static void edge_cases(void) {
    const char *path = tmpdb("edge");
    cdb *db, *two;
    void *v;
    size_t n;
    OK(cdb_open(path, NULL, &db));
    OK(cdb_flush(db));                                    /* nothing to flush */
    OK(cdb_put(db, "", 0, "empty", 5, true));             /* empty key */
    OK(cdb_put(db, "k", 1, "", 0, true));                 /* empty value */
    OK(cdb_put(db, "\0\xff\0", 3, "bin", 3, true));       /* binary key */
    size_t big = 6 << 20;                                 /* larger than a memtable */
    uint8_t *blob = malloc(big);
    memset(blob, 0x5a, big);
    OK(cdb_put(db, "big", 3, blob, big, false));
    CHECK(cdb_put(db, NULL, 5, "x", 1, false) == CDB_INVALID);
    for (int round = 0; round < 2; round++) {
        OK(cdb_get(db, NULL, "", 0, &v, &n));
        CHECK(n == 5 && memcmp(v, "empty", 5) == 0);
        free(v);
        OK(cdb_get(db, NULL, "k", 1, &v, &n));
        CHECK(n == 0);
        free(v);
        OK(cdb_get(db, NULL, "\0\xff\0", 3, &v, &n));
        CHECK(n == 3);
        free(v);
        OK(cdb_get(db, NULL, "big", 3, &v, &n));
        CHECK(n == big && memcmp(v, blob, n) == 0);
        free(v);
        CHECK(cdb_get(db, NULL, "nope", 4, &v, &n) == CDB_NOTFOUND);
        OK(cdb_flush(db));
    }
    CHECK(cdb_open(path, NULL, &two) == CDB_BUSY);
    free(blob);
    cdb_close(db);

    /* Losing the manifest must be reported, not answered by deleting data. */
    char f[600];
    snprintf(f, sizeof f, "%s/MANIFEST", path);
    unlink(f);
    CHECK(cdb_open(path, NULL, &db) == CDB_CORRUPTION);
    wipe(path);
}

/*
 * Concurrency: writers move money between accounts in atomic batches while
 * readers check that the total never changes, at any instant, on any path.
 */
enum { ACCTS = 64, WRITERS = 4, TRANSFERS = 1500 };
static cdb *bank;
static pthread_mutex_t acct_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int writers_left;
static int64_t balance(const cdb_snapshot *s, int a) {
    char k[32];
    void *v;
    size_t n;
    int64_t x;
    OK(cdb_get(bank, s, k, key_of(a, k), &v, &n));
    memcpy(&x, v, 8);
    free(v);
    return x;
}
static void *transfer(void *arg) {
    uint64_t s = (uint64_t)(uintptr_t)arg + 99;
    cdb_batch *b = cdb_batch_new();
    char k[32];
    for (int i = 0; i < TRANSFERS; i++) {
        int from = (int)(rnd(&s) % ACCTS), to = (int)((uint64_t)(from + 1) + rnd(&s) % (ACCTS - 1)) % ACCTS;
        pthread_mutex_lock(&acct_mu);
        int64_t amt = (int64_t)(rnd(&s) % 100), x = balance(NULL, from) - amt, y = balance(NULL, to) + amt;
        cdb_batch_clear(b);
        OK(cdb_batch_put(b, k, key_of(from, k), &x, 8));
        OK(cdb_batch_put(b, k, key_of(to, k), &y, 8));
        OK(cdb_write(bank, b, i % 100 == 0));
        pthread_mutex_unlock(&acct_mu);
        /* Unrelated traffic keeps flushes and compactions running. */
        uint8_t junk[200];
        memset(junk, i, sizeof junk);
        int id = 1000 + (int)(rnd(&s) % 2000);
        OK(cdb_put(bank, k, key_of(id, k), junk, sizeof junk, false));
    }
    cdb_batch_free(b);
    atomic_fetch_sub(&writers_left, 1);
    return NULL;
}
static void *audit(void *arg) {
    (void)arg;
    while (atomic_load(&writers_left) > 0) {
        cdb_snapshot *s = cdb_snapshot_get(bank);
        int64_t total = 0;
        for (int a = 0; a < ACCTS; a++) total += balance(s, a);
        CHECK(total == ACCTS * 1000);
        cdb_iter *it = cdb_iter_new(bank, s);
        total = 0;
        for (cdb_iter_first(it); cdb_iter_valid(it); cdb_iter_next(it)) {
            size_t n;
            const char *k = cdb_iter_key(it, &n);
            if (atoi(k + 2) >= ACCTS) continue;
            int64_t x;
            memcpy(&x, cdb_iter_value(it, &n), 8);
            total += x;
        }
        OK(cdb_iter_status(it));
        CHECK(total == ACCTS * 1000);
        cdb_iter_free(it);
        cdb_snapshot_release(bank, s);
    }
    return NULL;
}
static void concurrent_invariant(void) {
    const char *path = tmpdb("bank");
    char k[32];
    OK(cdb_open(path, &small, &bank));
    int64_t x = 1000;
    for (int a = 0; a < ACCTS; a++) OK(cdb_put(bank, k, key_of(a, k), &x, 8, false));
    pthread_t w[WRITERS], r[3];
    atomic_store(&writers_left, WRITERS);
    for (int i = 0; i < WRITERS; i++) pthread_create(&w[i], NULL, transfer, (void *)(uintptr_t)i);
    for (int i = 0; i < 3; i++) pthread_create(&r[i], NULL, audit, NULL);
    for (int i = 0; i < WRITERS; i++) pthread_join(w[i], NULL);
    for (int i = 0; i < 3; i++) pthread_join(r[i], NULL);
    cdb_close(bank);
    wipe(path);
}

int main(void) {
    puts("database:");
    RUN(edge_cases);
    RUN(model);
    RUN(deletes_reclaim_space);
    RUN(concurrent_invariant);
    return 0;
}
