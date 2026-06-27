#ifndef TEST_H
#define TEST_H
#include "cinder.h"
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            abort();                                                      \
        }                                                                 \
    } while (0)
#define OK(e)                                                             \
    do {                                                                  \
        cdb_status s_ = (e);                                              \
        if (s_) {                                                         \
            fprintf(stderr, "%s:%d: %s: %s\n", __FILE__, __LINE__, #e, cdb_strerror(s_)); \
            abort();                                                      \
        }                                                                 \
    } while (0)
#define RUN(f)                                                            \
    do {                                                                  \
        printf("  %-34s", #f);                                            \
        fflush(stdout);                                                   \
        f();                                                              \
        puts("ok");                                                       \
    } while (0)

static inline uint64_t rnd(uint64_t *s) {
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s * UINT64_C(0x2545f4914f6cdd1d) >> 16;
}
/* Remove a database directory (one level deep). */
static inline void wipe(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));)
        if (e->d_name[0] != '.') unlinkat(dirfd(d), e->d_name, 0);
    closedir(d);
    rmdir(dir);
}
static inline const char *tmpdb(const char *name) {
    static char p[512];
    const char *t = getenv("TMPDIR");
    snprintf(p, sizeof p, "%s/cinder-%s-%ld", t ? t : "/tmp", name, (long)getpid());
    wipe(p);
    return p;
}
#endif
