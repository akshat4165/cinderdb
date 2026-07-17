/* Throughput benchmark: 16-byte keys, 100-byte values. bench [N] [DIR] */
#include "cinder.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static cdb *db;
static uint64_t N = 1000000;
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void die(cdb_status s) {
    if (s) { fprintf(stderr, "bench: %s\n", cdb_strerror(s)); exit(1); }
}
static uint64_t mix(uint64_t x) {
    x = (x ^ x >> 30) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ x >> 27) * UINT64_C(0x94d049bb133111eb);
    return x ^ x >> 31;
}
static void key(char *k, uint64_t i) { snprintf(k, 17, "%016llx", (unsigned long long)i); }
static void report(const char *name, uint64_t ops, double t) {
    printf("%-28s %10.0f ops/s  %7.2f us/op\n", name, (double)ops / t, t * 1e6 / (double)ops);
    fflush(stdout);
}

static void fill(const char *name, bool random, uint64_t n, bool sync) {
    char k[17], v[100];
    memset(v, 'v', sizeof v);
    double t = now();
    for (uint64_t i = 0; i < n; i++) {
        key(k, random ? mix(i) : i);
        memcpy(v, &i, 8);
        die(cdb_put(db, k, 16, v, sizeof v, sync));
    }
    report(name, n, now() - t);
}

enum { PER_THREAD = 400 };
static void *sync_writer(void *arg) {
    char k[17];
    for (uint64_t i = 0; i < PER_THREAD; i++) {
        key(k, mix((uint64_t)(uintptr_t)arg << 32 | i));
        die(cdb_put(db, k, 16, k, 16, true));
    }
    return NULL;
}
static uint64_t reads_per_thread;
static void *random_reader(void *arg) {
    char k[17];
    for (uint64_t i = 0; i < reads_per_thread; i++) {
        void *v;
        size_t n;
        key(k, mix(mix(i ^ (uint64_t)(uintptr_t)arg << 40) % N));
        die(cdb_get(db, NULL, k, 16, &v, &n));
        free(v);
    }
    return NULL;
}
static void threads(const char *name, void *(*fn)(void *), int n, uint64_t ops) {
    pthread_t t[64];
    double s = now();
    for (int i = 0; i < n; i++) pthread_create(&t[i], NULL, fn, (void *)(uintptr_t)(i + 1));
    for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
    report(name, ops, now() - s);
}

int main(int argc, char **argv) {
    if (argc > 1) N = strtoull(argv[1], NULL, 10);
    char dir[512];
    if (argc > 2) snprintf(dir, sizeof dir, "%s", argv[2]);
    else snprintf(dir, sizeof dir, "/tmp/cinder-bench-%ld", (long)getpid());
    die(cdb_open(dir, NULL, &db));
    printf("%llu entries, 16-byte keys, 100-byte values\n", (unsigned long long)N);

    fill("random fill", true, N, false);
    cdb_stats s;
    double t = now();
    die(cdb_compact_all(db));
    printf("%-28s %10.2f s\n", "full compaction", now() - t);
    cdb_get_stats(db, &s);
    printf("%-28s %10.2f x\n", "write amplification", (double)s.written_bytes / (double)s.user_bytes);

    reads_per_thread = N / 4;
    threads("random read, 1 thread", random_reader, 1, reads_per_thread);
    threads("random read, 4 threads", random_reader, 4, 4 * reads_per_thread);

    char k[17];
    t = now();
    for (uint64_t i = 0; i < N / 4; i++) {
        void *v;
        size_t n;
        key(k, mix(N + i));
        if (cdb_get(db, NULL, k, 16, &v, &n) == CDB_OK) free(v);
    }
    report("read missing key", N / 4, now() - t);

    uint64_t count = 0;
    t = now();
    cdb_iter *it = cdb_iter_new(db, NULL);
    for (cdb_iter_first(it); cdb_iter_valid(it); cdb_iter_next(it)) count++;
    cdb_iter_free(it);
    report("sequential scan", count, now() - t);

    threads("synced write, 1 thread", sync_writer, 1, PER_THREAD);
    cdb_stats a;
    cdb_get_stats(db, &s);
    threads("synced write, 16 threads", sync_writer, 16, 16 * PER_THREAD);
    cdb_get_stats(db, &a);
    printf("%-28s %10.2f writes\n", "  shared by each fsync",
           (double)(a.writes - s.writes) / (double)(a.write_groups - s.write_groups));
    cdb_close(db);
    if (argc <= 2) {
        char cmd[600];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
        if (system(cmd) != 0) return 1;
    }
    return 0;
}
