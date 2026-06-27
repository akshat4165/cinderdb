/* Crash-recovery tests. */
#include "test.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

static const cdb_options small = {.memtable_bytes = 96 << 10, .table_bytes = 16 << 10,
                                  .level1_bytes = 64 << 10};

static void value_for(uint32_t i, uint8_t *v, size_t n) {
    uint64_t s = i + 1;
    for (size_t j = 0; j < n; j++) v[j] = (uint8_t)rnd(&s);
}

/*
 * A child writes numbered records, acknowledging each through a pipe only
 * after a write returns, and is killed with SIGKILL at a random moment. After
 * each kill, every acknowledged record must be there and the records must form
 * an unbroken prefix. The database is reused, so damage would accumulate.
 */
static void kill9(void) {
    const char *path = tmpdb("kill");
    uint32_t next = 0;
    uint64_t s = 7;
    for (int round = 0; round < 25; round++) {
        int p[2];
        CHECK(pipe(p) == 0);
        fflush(stdout);
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            close(p[0]);
            cdb *db;
            if (cdb_open(path, &small, &db)) _exit(3);
            for (uint32_t i = next;; i++) {
                char k[32];
                uint8_t v[150];
                value_for(i, v, sizeof v);
                size_t kn = (size_t)snprintf(k, sizeof k, "%08x", i * 2654435761u);
                if (cdb_put(db, k, kn, v, sizeof v, i % 64 == 0)) _exit(4);
                if (write(p[1], &i, 4) != 4) _exit(5);
            }
        }
        close(p[1]);
        struct timespec ts = {0, (long)(5 + rnd(&s) % 60) * 1000000};
        uint32_t got, acked = next;
        nanosleep(&ts, NULL);
        int ws;
        CHECK(waitpid(pid, &ws, WNOHANG) == 0); /* still running: no error */
        kill(pid, SIGKILL);
        while (read(p[0], &got, 4) == 4) acked = got + 1;
        close(p[0]);
        waitpid(pid, &ws, 0);

        cdb *db;
        OK(cdb_open(path, &small, &db));
        uint32_t i = 0;
        for (;; i++) {
            char k[32];
            uint8_t want[150];
            void *v;
            size_t n, kn = (size_t)snprintf(k, sizeof k, "%08x", i * 2654435761u);
            cdb_status st = cdb_get(db, NULL, k, kn, &v, &n);
            if (st == CDB_NOTFOUND) break;
            OK(st);
            value_for(i, want, sizeof want);
            CHECK(n == sizeof want && memcmp(v, want, n) == 0);
            free(v);
        }
        CHECK(i >= acked); /* nothing acknowledged was lost */
        cdb_iter *it = cdb_iter_new(db, NULL);
        uint32_t count = 0;
        for (cdb_iter_first(it); cdb_iter_valid(it); cdb_iter_next(it)) count++;
        OK(cdb_iter_status(it));
        CHECK(count == i); /* nothing beyond the prefix */
        cdb_iter_free(it);
        cdb_close(db);
        next = i;
    }
    CHECK(next > 100);
    wipe(path);
}

static char *only_wal(const char *dir) {
    static char f[1024];
    DIR *d = opendir(dir);
    int n = 0;
    for (struct dirent *e; (e = readdir(d));) {
        size_t l = strlen(e->d_name);
        if (l > 4 && strcmp(e->d_name + l - 4, ".wal") == 0) {
            snprintf(f, sizeof f, "%s/%s", dir, e->d_name);
            n++;
        }
    }
    closedir(d);
    CHECK(n == 1);
    return f;
}

/*
 * Cut the log at every possible byte, or damage that byte, as a power failure
 * might. Each batch writes three keys; recovery must give a prefix of whole
 * batches, and the database must accept writes afterwards.
 */
static void torn_log(void) {
    enum { BATCHES = 12 };
    char path[512];
    snprintf(path, sizeof path, "%s", tmpdb("torn"));
    cdb *db;
    OK(cdb_open(path, NULL, &db));
    cdb_batch *b = cdb_batch_new();
    for (int i = 0; i < BATCHES; i++) {
        cdb_batch_clear(b);
        for (int j = 0; j < 3; j++) {
            char k[8] = {(char)('a' + j), (char)('A' + i)};
            OK(cdb_batch_put(b, k, 2, &i, sizeof i));
        }
        OK(cdb_write(db, b, false));
    }
    cdb_batch_free(b);
    cdb_close(db);
    static uint8_t log[8192];
    int fd = open(only_wal(path), O_RDONLY);
    ssize_t size = read(fd, log, sizeof log);
    close(fd);
    CHECK(size > 0 && size < (ssize_t)sizeof log);

    for (int mode = 0; mode < 2; mode++)
        for (ssize_t cut = 0; cut <= size; cut++) {
            wipe(path);
            OK(cdb_open(path, NULL, &db));
            cdb_close(db);
            fd = open(only_wal(path), O_WRONLY | O_TRUNC);
            if (mode == 0) {
                CHECK(write(fd, log, (size_t)cut) == cut);
            } else {
                if (cut == size) { close(fd); break; }
                log[cut] ^= 0x10;
                CHECK(write(fd, log, (size_t)size) == size);
                log[cut] ^= 0x10;
            }
            close(fd);
            OK(cdb_open(path, NULL, &db));
            int have = 0;
            bool ended = false;
            for (int i = 0; i < BATCHES; i++) {
                int found = 0;
                for (int j = 0; j < 3; j++) {
                    char k[2] = {(char)('a' + j), (char)('A' + i)};
                    void *v;
                    size_t n;
                    found += cdb_get(db, NULL, k, 2, &v, &n) == CDB_OK;
                    free(v);
                }
                CHECK(found == 0 || found == 3); /* atomic */
                CHECK(!(ended && found));        /* prefix */
                if (!found) ended = true;
                else have++;
            }
            CHECK(have == cut * BATCHES / size); /* batches are equal-sized */
            OK(cdb_put(db, "z", 1, "z", 1, true));
            cdb_close(db);
        }
    wipe(path);
}

int main(void) {
    puts("crash:");
    RUN(torn_log);
    RUN(kill9);
    return 0;
}
