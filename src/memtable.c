#include "memtable.h"

#include <stdatomic.h>
#include <stdlib.h>

enum { MAX_HEIGHT = 12, ARENA_BLOCK = 64 * 1024 };

typedef struct node {
    slice key, val;
    _Atomic(struct node *) next[]; /* `height` links */
} node;

typedef struct chunk {
    struct chunk *prev;
    _Alignas(16) uint8_t data[];
} chunk;

struct memtable {
    chunk *chunks;
    uint8_t *ptr, *lim;
    size_t bytes;
    _Atomic int height;
    uint64_t rng;
    node *head;
};

/* Nodes live exactly as long as the memtable, so a bump allocator makes
 * allocation nearly free and means readers never race with free(). */
static void *arena_alloc(memtable *m, size_t n) {
    n = (n + 7) & ~(size_t)7;
    if ((size_t)(m->lim - m->ptr) < n) {
        size_t sz = n > ARENA_BLOCK / 4 ? n : ARENA_BLOCK;
        chunk *c = xmalloc(sizeof *c + sz);
        c->prev = m->chunks;
        m->chunks = c;
        m->bytes += sz;
        if (sz == n) return c->data; /* oversized: keep using current block */
        m->ptr = c->data;
        m->lim = c->data + sz;
    }
    void *p = m->ptr;
    m->ptr += n;
    return p;
}

static node *node_new(memtable *m, int height) {
    node *n = arena_alloc(m, sizeof *n + (size_t)height * sizeof n->next[0]);
    for (int i = 0; i < height; i++) atomic_init(&n->next[i], NULL);
    return n;
}

memtable *mem_new(void) {
    memtable *m = xcalloc(1, sizeof *m);
    static uint8_t empty[1];
    m->ptr = m->lim = empty;
    atomic_init(&m->height, 1);
    m->rng = UINT64_C(0x2545f4914f6cdd1d);
    m->head = node_new(m, MAX_HEIGHT);
    return m;
}

void mem_free(memtable *m) {
    if (!m) return;
    for (chunk *c = m->chunks, *prev; c; c = prev) {
        prev = c->prev;
        free(c);
    }
    free(m);
}

size_t mem_bytes(const memtable *m) { return m->bytes; }
bool mem_empty(const memtable *m) {
    return atomic_load_explicit(&m->head->next[0], memory_order_acquire) == NULL;
}

/* First node with key >= k; fills prev[] with predecessors when non-NULL. */
static node *find_ge(const memtable *m, slice k, node **prev) {
    int lvl = atomic_load_explicit(&m->height, memory_order_relaxed) - 1;
    node *x = m->head;
    for (;;) {
        node *n = atomic_load_explicit(&x->next[lvl], memory_order_acquire);
        if (n && ikey_cmp(n->key, k) < 0) {
            x = n;
            continue;
        }
        if (prev) prev[lvl] = x;
        if (lvl-- == 0) return n;
    }
}

static int random_height(memtable *m) {
    m->rng ^= m->rng << 13;
    m->rng ^= m->rng >> 7;
    m->rng ^= m->rng << 17;
    int h = 1;
    for (uint64_t r = m->rng >> 16; h < MAX_HEIGHT && (r & 3) == 0; r >>= 2) h++;
    return h;
}

void mem_add(memtable *m, uint64_t seq, int type, slice user, slice val) {
    uint8_t *d = arena_alloc(m, user.n + 8 + val.n);
    if (user.n) memcpy(d, user.p, user.n);
    put_u64(d + user.n, make_tag(seq, type));
    if (val.n) memcpy(d + user.n + 8, val.p, val.n);

    int h = random_height(m), cur = atomic_load_explicit(&m->height, memory_order_relaxed);
    node *n = node_new(m, h), *prev[MAX_HEIGHT];
    n->key = (slice){d, user.n + 8};
    n->val = (slice){d + user.n + 8, val.n};
    find_ge(m, n->key, prev);
    for (int i = cur; i < h; i++) prev[i] = m->head;
    /* A reader that sees the new height early finds NULL links in head and
     * simply drops a level, so relaxed is enough. */
    if (h > cur) atomic_store_explicit(&m->height, h, memory_order_relaxed);

    /* Link bottom-up. The release store publishes the node's contents: a
     * reader that acquires the pointer sees a fully built node. */
    for (int i = 0; i < h; i++) {
        node *succ = atomic_load_explicit(&prev[i]->next[i], memory_order_relaxed);
        atomic_store_explicit(&n->next[i], succ, memory_order_relaxed);
        atomic_store_explicit(&prev[i]->next[i], n, memory_order_release);
    }
}

bool mem_get(const memtable *m, slice lookup, int *type, slice *val) {
    node *n = find_ge(m, lookup, NULL);
    if (!n || slice_cmp(ikey_user(n->key), ikey_user(lookup)) != 0) return false;
    *type = (int)(ikey_tag(n->key) & 0xff);
    *val = n->val;
    return true;
}

typedef struct { iter base; const memtable *m; node *cur; } mem_it;

static void mi_set(mem_it *it, node *n) {
    it->cur = n;
    if ((it->base.valid = n != NULL)) {
        it->base.key = n->key;
        it->base.val = n->val;
    }
}
static void mi_seek(iter *b, slice k) {
    mem_it *it = (mem_it *)b;
    mi_set(it, k.p ? find_ge(it->m, k, NULL)
                   : atomic_load_explicit(&it->m->head->next[0], memory_order_acquire));
}
static void mi_next(iter *b) {
    mem_it *it = (mem_it *)b;
    mi_set(it, atomic_load_explicit(&it->cur->next[0], memory_order_acquire));
}
static void mi_free(iter *b) { free(b); }

iter *mem_iter(const memtable *m) {
    static const iter_ops ops = {mi_seek, mi_next, mi_free};
    mem_it *it = xcalloc(1, sizeof *it);
    it->base.ops = &ops;
    it->m = m;
    return &it->base;
}
