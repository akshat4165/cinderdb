/* Unit tests for the internal modules. */
#include "memtable.h"
#include "table.h"
#include "test.h"
#include "wal.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>

static void crc_vectors(void) {
    /* RFC 3720 appendix B.4 */
    uint8_t b[32] = {0};
    CHECK(crc32c(0, "123456789", 9) == 0xe3069283u);
    CHECK(crc32c(0, b, 32) == 0x8a9136aau);
    memset(b, 0xff, 32);
    CHECK(crc32c(0, b, 32) == 0x62a8ab43u);
    uint8_t r[300];
    uint64_t s = 1;
    for (size_t i = 0; i < sizeof r; i++) r[i] = (uint8_t)rnd(&s);
    for (size_t n = 0; n < sizeof r; n++) CHECK(crc32c(0, r, n) == crc32c_sw(0, r, n));
    CHECK(crc32c(crc32c(0, r, 100), r + 100, 200) == crc32c(0, r, 300));
}

static void varints(void) {
    uint64_t v[] = {0, 1, 127, 128, 300, UINT32_MAX, UINT64_MAX}, x;
    for (size_t i = 0; i < sizeof v / sizeof *v; i++) {
        buf b = {0};
        buf_varint(&b, v[i]);
        CHECK(get_varint(b.p, b.p + b.n, &x) == b.p + b.n && x == v[i]);
        CHECK(get_varint(b.p, b.p + b.n - 1, &x) == NULL);
        buf_free(&b);
    }
    uint8_t bad[11];
    memset(bad, 0x80, sizeof bad);
    CHECK(get_varint(bad, bad + sizeof bad, &x) == NULL);
}

static slice mk(char *b, uint64_t v) {
    return (slice){(uint8_t *)b, (size_t)snprintf(b, 32, "key%08llu", (unsigned long long)v)};
}

static void memtable_versions(void) {
    memtable *m = mem_new();
    char k[32];
    for (uint64_t i = 0; i < 2000; i++)
        mem_add(m, i + 1, i % 7 == 3 ? T_DEL : T_PUT, mk(k, i % 100), (slice){(uint8_t *)&i, 8});
    for (uint64_t snap = 1; snap <= 2000; snap += 13)
        for (uint64_t key = 0; key < 100; key++) {
            buf l = {0};
            int type;
            slice val;
            ikey_build(&l, mk(k, key), make_tag(snap, T_PUT));
            bool got = mem_get(m, (slice){l.p, l.n}, &type, &val);
            CHECK(got == (snap >= key + 1));
            if (got) {
                uint64_t want = key + (snap - 1 - key) / 100 * 100, v;
                memcpy(&v, val.p, 8);
                CHECK(v == want && type == (want % 7 == 3 ? T_DEL : T_PUT));
            }
            buf_free(&l);
        }
    mem_free(m);
}

/* Readers race a writer; whatever they see must be sorted and complete. */
static memtable *shared;
static _Atomic uint64_t published;
static void *reader(void *arg) {
    (void)arg;
    uint64_t seen;
    do {
        seen = atomic_load(&published);
        uint64_t n = 0;
        buf prev = {0};
        iter *it = mem_iter(shared);
        for (it->ops->seek(it, (slice){0}); it->valid; it->ops->next(it), n++) {
            CHECK(!prev.n || ikey_cmp((slice){prev.p, prev.n}, it->key) < 0);
            CHECK(it->val.n == 8);
            prev.n = 0;
            buf_append(&prev, it->key.p, it->key.n);
        }
        CHECK(n >= seen);
        it->ops->free(it);
        buf_free(&prev);
    } while (seen < 20000);
    return NULL;
}
static void memtable_concurrent(void) {
    shared = mem_new();
    pthread_t t[3];
    for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, reader, NULL);
    uint64_t s = 42;
    char k[32];
    for (uint64_t i = 1; i <= 20000; i++) {
        mem_add(shared, i, T_PUT, mk(k, rnd(&s) % 5000), (slice){(uint8_t *)&i, 8});
        atomic_store(&published, i);
    }
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    mem_free(shared);
}

static void build_table(const char *path, uint64_t n) {
    tbuilder *b;
    buf ik = {0};
    char k[32];
    OK(tb_new(path, &b));
    for (uint64_t i = 0; i < n; i++) {
        ikey_build(&ik, mk(k, i * 2), make_tag(5, T_PUT));
        OK(tb_add(b, (slice){ik.p, ik.n}, (slice){(uint8_t *)&i, i % 9}));
    }
    OK(tb_finish(b, false));
    tb_free(b);
    buf_free(&ik);
}

static void table_lookup(void) {
    const char *path = tmpdb("tbl");
    enum { N = 5000 };
    build_table(path, N);
    table *t;
    OK(table_open(path, 1, &t));
    int type;
    slice val;
    char k[32];
    buf l = {0};
    for (uint64_t i = 0; i < 2 * N + 2; i++) {
        ikey_build(&l, mk(k, i), make_tag(9, T_PUT));
        cdb_status st = table_get(t, (slice){l.p, l.n}, &type, &val);
        if (i % 2 == 0 && i < 2 * N) OK(st);
        else CHECK(st == CDB_NOTFOUND);
        if (!st) CHECK(val.n == i / 2 % 9 && memcmp(val.p, &(uint64_t){i / 2}, val.n) == 0);
        /* Seek lands on the next even key. */
        iter *it = table_iter(t);
        it->ops->seek(it, (slice){l.p, l.n});
        uint64_t want = (i + 1) / 2 * 2;
        CHECK(it->valid == (want < 2 * N) && !it->st);
        if (it->valid) CHECK(slice_cmp(ikey_user(it->key), mk(k, want)) == 0);
        it->ops->free(it);
        /* A version newer than the snapshot is invisible. */
        ikey_build(&l, mk(k, i), make_tag(4, T_PUT));
        CHECK(table_get(t, (slice){l.p, l.n}, &type, &val) == CDB_NOTFOUND);
    }
    buf_free(&l);
    table_unref(t);
    unlink(path);
}

/* Flip every byte of a table in turn. Reading must report corruption or give
 * exactly the right data; it must never crash or return something wrong. */
static void table_bitflips(void) {
    const char *path = tmpdb("flip");
    enum { N = 300 };
    build_table(path, N);
    int fd = open(path, O_RDWR);
    off_t size = lseek(fd, 0, SEEK_END);
    int detected = 0;
    for (off_t off = 0; off < size; off++) {
        uint8_t c, bad;
        CHECK(pread(fd, &c, 1, off) == 1);
        bad = c ^ 0x40;
        CHECK(pwrite(fd, &bad, 1, off) == 1);
        table *t;
        cdb_status st = table_open(path, 1, &t);
        if (!st) {
            iter *it = table_iter(t);
            uint64_t n = 0;
            char k[32];
            for (it->ops->seek(it, (slice){0}); it->valid; it->ops->next(it), n++)
                CHECK(slice_cmp(ikey_user(it->key), mk(k, n * 2)) == 0);
            CHECK(it->st || n == N);
            st = it->st;
            it->ops->free(it);
            table_unref(t);
        }
        detected += st == CDB_CORRUPTION;
        CHECK(pwrite(fd, &c, 1, off) == 1);
    }
    CHECK(detected >= size - 4); /* 4 footer bytes are padding */
    close(fd);
    unlink(path);
}

int main(void) {
    puts("unit:");
    RUN(crc_vectors);
    RUN(varints);
    RUN(memtable_versions);
    RUN(memtable_concurrent);
    RUN(table_lookup);
    RUN(table_bitflips);
    return 0;
}
