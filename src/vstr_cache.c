/* SPDX-License-Identifier: MIT */
#include <vitastream/vitastream.h>
#include <stdlib.h>

typedef struct CacheNode {
    uint64_t          key;
    void             *data;
    size_t            size;
    uint32_t          pins;
    struct CacheNode *prev;
    struct CacheNode *next;
} CacheNode;

struct VstrCache {
    size_t          budget;
    size_t          used;
    size_t          pinned;
    uint32_t        count;
    CacheNode      *head; /* MRU */
    CacheNode      *tail; /* LRU */
    uint64_t        hits;
    uint64_t        misses;
    uint64_t        evictions;
};

static void unlink_node(VstrCache *c, CacheNode *n) {
    if (n->prev) n->prev->next = n->next;
    else c->head = n->next;
    if (n->next) n->next->prev = n->prev;
    else c->tail = n->prev;
    n->prev = n->next = NULL;
}

static void push_front(VstrCache *c, CacheNode *n) {
    n->prev = NULL;
    n->next = c->head;
    if (c->head) c->head->prev = n;
    else c->tail = n;
    c->head = n;
}

static CacheNode *find_node(const VstrCache *c, uint64_t key) {
    for (CacheNode *n = c->head; n; n = n->next) {
        if (n->key == key) return n;
    }
    return NULL;
}

static void free_node(VstrCache *c, CacheNode *n) {
    unlink_node(c, n);
    c->used -= n->size;
    if (n->pins > 0u) c->pinned -= n->size;
    c->count--;
    free(n->data);
    free(n);
}

static bool evict_one_lru(VstrCache *c) {
    for (CacheNode *n = c->tail; n; n = n->prev) {
        if (n->pins == 0u) {
            free_node(c, n);
            c->evictions++;
            return true;
        }
    }
    return false;
}

VstrCache *vstr_cache_create(size_t budget_bytes) {
    if (budget_bytes == 0u) return NULL;
    VstrCache *c = (VstrCache *)calloc(1, sizeof(VstrCache));
    if (!c) return NULL;
    c->budget = budget_bytes;
    return c;
}

void vstr_cache_destroy(VstrCache *cache) {
    if (!cache) return;
    CacheNode *n = cache->head;
    while (n) {
        CacheNode *next = n->next;
        free(n->data);
        free(n);
        n = next;
    }
    free(cache);
}

VstrResult vstr_cache_put(VstrCache *cache, uint64_t key, void *data, size_t size, bool pin_now) {
    if (!cache || (!data && size > 0u)) return VSTR_ERR_INVALID_ARG;
    if (size > cache->budget) return VSTR_ERR_FULL;

    CacheNode *existing = find_node(cache, key);
    if (existing) {
        if (existing->pins > 0u) return VSTR_ERR_BUSY;
        free_node(cache, existing);
    }

    while (cache->used + size > cache->budget) {
        if (!evict_one_lru(cache)) {
            return VSTR_ERR_FULL;
        }
    }

    CacheNode *n = (CacheNode *)calloc(1, sizeof(CacheNode));
    if (!n) return VSTR_ERR_NO_MEM;
    n->key = key;
    n->data = data;
    n->size = size;
    n->pins = pin_now ? 1u : 0u;
    push_front(cache, n);

    cache->used += size;
    if (pin_now) cache->pinned += size;
    cache->count++;
    return VSTR_OK;
}

const void *vstr_cache_acquire(VstrCache *cache, uint64_t key, size_t *out_size) {
    if (!cache) return NULL;
    CacheNode *n = find_node(cache, key);
    if (!n) {
        cache->misses++;
        return NULL;
    }
    cache->hits++;
    if (n->pins == 0u) cache->pinned += n->size;
    n->pins++;
    if (n != cache->head) {
        unlink_node(cache, n);
        push_front(cache, n);
    }
    if (out_size) *out_size = n->size;
    return n->data;
}

void vstr_cache_release(VstrCache *cache, uint64_t key) {
    if (!cache) return;
    CacheNode *n = find_node(cache, key);
    if (!n || n->pins == 0u) return;
    n->pins--;
    if (n->pins == 0u) cache->pinned -= n->size;
}

bool vstr_cache_evict_key(VstrCache *cache, uint64_t key) {
    if (!cache) return false;
    CacheNode *n = find_node(cache, key);
    if (!n || n->pins > 0u) return false;
    free_node(cache, n);
    cache->evictions++;
    return true;
}

void vstr_cache_purge_unpinned(VstrCache *cache) {
    if (!cache) return;
    while (evict_one_lru(cache)) {}
}

void vstr_cache_get_stats(const VstrCache *cache, VstrCacheStats *out_stats) {
    if (!cache || !out_stats) return;
    out_stats->budget_bytes = cache->budget;
    out_stats->used_bytes   = cache->used;
    out_stats->pinned_bytes = cache->pinned;
    out_stats->entry_count  = cache->count;
    out_stats->hits         = cache->hits;
    out_stats->misses       = cache->misses;
    out_stats->evictions    = cache->evictions;
}
