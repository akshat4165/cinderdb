/* Command-line front end: cinder DIR COMMAND [ARGS] */
#include "cinder.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int usage(void) {
    fputs("usage: cinder DIR put KEY VALUE\n"
          "       cinder DIR get KEY\n"
          "       cinder DIR del KEY\n"
          "       cinder DIR scan [FROM [TO]]     (FROM <= key < TO)\n"
          "       cinder DIR load                 (tab-separated pairs on stdin)\n"
          "       cinder DIR compact | stats\n", stderr);
    return 2;
}

static cdb_status load(cdb *db) {
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    cdb_status st = CDB_OK;
    while (!st && (n = getline(&line, &cap, stdin)) > 0) {
        if (line[n - 1] == '\n') n--;
        char *tab = memchr(line, '\t', (size_t)n);
        if (!tab) continue;
        size_t kn = (size_t)(tab - line);
        st = cdb_put(db, line, kn, tab + 1, (size_t)n - kn - 1, false);
    }
    free(line);
    return st ? st : cdb_flush(db);
}

static cdb_status scan(cdb *db, const char *from, const char *to) {
    cdb_iter *it = cdb_iter_new(db, NULL);
    size_t tn = to ? strlen(to) : 0;
    if (from) cdb_iter_seek(it, from, strlen(from));
    else cdb_iter_first(it);
    for (; cdb_iter_valid(it); cdb_iter_next(it)) {
        size_t kn, vn;
        const void *k = cdb_iter_key(it, &kn), *v = cdb_iter_value(it, &vn);
        if (to) {
            int c = memcmp(k, to, kn < tn ? kn : tn);
            if (c > 0 || (c == 0 && kn >= tn)) break;
        }
        fwrite(k, 1, kn, stdout);
        putchar('\t');
        fwrite(v, 1, vn, stdout);
        putchar('\n');
    }
    cdb_status st = cdb_iter_status(it);
    cdb_iter_free(it);
    return st;
}

int main(int argc, char **argv) {
    if (argc < 3) return usage();
    const char *cmd = argv[2], *a = argc > 3 ? argv[3] : NULL, *b = argc > 4 ? argv[4] : NULL;
    cdb *db;
    cdb_status st = cdb_open(argv[1], NULL, &db);
    if (st) {
        fprintf(stderr, "cinder: %s: %s\n", argv[1], cdb_strerror(st));
        return 1;
    }
    if (!strcmp(cmd, "put") && b) {
        st = cdb_put(db, a, strlen(a), b, strlen(b), true);
    } else if (!strcmp(cmd, "get") && a) {
        void *v;
        size_t n;
        if (!(st = cdb_get(db, NULL, a, strlen(a), &v, &n))) {
            fwrite(v, 1, n, stdout);
            putchar('\n');
            free(v);
        }
    } else if (!strcmp(cmd, "del") && a) {
        st = cdb_delete(db, a, strlen(a), true);
    } else if (!strcmp(cmd, "scan")) {
        st = scan(db, a, b);
    } else if (!strcmp(cmd, "load")) {
        st = load(db);
    } else if (!strcmp(cmd, "compact")) {
        st = cdb_compact_all(db);
    } else if (!strcmp(cmd, "stats")) {
        cdb_stats s;
        cdb_get_stats(db, &s);
        puts("level  files        bytes");
        for (int l = 0; l < 7; l++) printf("%5d  %5d  %11" PRIu64 "\n", l, s.files[l], s.bytes[l]);
    } else {
        cdb_close(db);
        return usage();
    }
    cdb_close(db);
    if (st) fprintf(stderr, "cinder: %s\n", cdb_strerror(st));
    return st ? 1 : 0;
}
