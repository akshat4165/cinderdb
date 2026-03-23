#include "wal.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

cdb_status wal_create(const char *path, int *fd) {
    *fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
    return *fd < 0 ? CDB_IO : CDB_OK;
}

cdb_status wal_append(int fd, buf *s, slice payload) {
    if (payload.n > UINT32_MAX) return CDB_INVALID;
    uint8_t hdr[8];
    put_u32(hdr + 4, (uint32_t)payload.n);
    put_u32(hdr, crc32c(crc32c(0, hdr + 4, 4), payload.p, payload.n));
    /* One write() per record, so a killed process leaves at most one torn. */
    s->n = 0;
    buf_append(s, hdr, 8);
    buf_append(s, payload.p, payload.n);
    return write_all(fd, s->p, s->n);
}

static cdb_status read_file(const char *path, buf *b) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return CDB_IO;
    struct stat sb;
    cdb_status st = fstat(fd, &sb) == 0 ? CDB_OK : CDB_IO;
    if (!st) buf_reserve(b, (size_t)sb.st_size + 1);
    while (!st) {
        buf_reserve(b, 4096);
        ssize_t r = read(fd, b->p + b->n, b->cap - b->n);
        if (r == 0) break;
        if (r > 0) b->n += (size_t)r;
        else if (errno != EINTR) st = CDB_IO;
    }
    close(fd);
    return st;
}

cdb_status wal_replay(const char *path, bool last, cdb_status (*fn)(void *, slice), void *arg) {
    buf b = {0};
    cdb_status st = read_file(path, &b);
    size_t off = 0;
    while (!st && off < b.n) {
        const uint8_t *p = b.p + off;
        size_t left = b.n - off;
        uint32_t len = left >= 8 ? get_u32(p + 4) : 0;
        if (left < 8 || len > left - 8 || crc32c(0, p + 4, (size_t)len + 4) != get_u32(p)) {
            if (!last) st = CDB_CORRUPTION;
            break;
        }
        st = fn(arg, (slice){p + 8, len});
        off += 8 + (size_t)len;
    }
    buf_free(&b);
    return st;
}
