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

#define CACHE_SLOT_EMPTY ((CacheNode *)0)
#define CACHE_SLOT_TOMB  ((CacheNode *)(uintptr_t)1)
#define CACHE_INIT_CAP   64u

struct VstrCache {
    size_t       budget;
    size_t       used;
    size_t       pinned;
    uint32_t     count;
    CacheNode   *head; /* MRU */
    CacheNode   *tail; /* LRU */
    CacheNode  **buckets;
    uint32_t     bucket_cap;
    uint32_t     bucket_used; /* live + tombstones */
    uint64_t     hits;
    uint64_t     misses;
    uint64_t     evictions;
};

static inline uint32_t hash_key_u32(uint64_t key) {
    key ^= key >> 33;
    key *= 0xFF51AFD7ED558CCDull;
    key ^= key >> 33;
    return (uint32_t)key;
}

static bool ht_rehash(VstrCache *c, uint32_t new_cap) {
    CacheNode **nb = (CacheNode **)calloc(new_cap, sizeof(CacheNode *));
    if (!nb) return false;
    uint32_t mask = new_cap - 1u;
    for (CacheNode *n = c->head; n; n = n->next) {
        uint32_t idx = hash_key_u32(n->key) & mask;
        while (nb[idx] != CACHE_SLOT_EMPTY) {
            idx = (idx + 1u) & mask;
        }
        nb[idx] = n;
    }
    free(c->buckets);
    c->buckets = nb;
    c->bucket_cap = new_cap;
    c->bucket_used = c->count;
    return true;
}

static bool ht_ensure_capacity(VstrCache *c) {
    if ((uint64_t)(c->bucket_used + 1u) * 10ull < (uint64_t)c->bucket_cap * 7ull) {
        return true;
    }
    uint32_t new_cap = c->bucket_cap;
    if ((uint64_t)(c->count + 1u) * 2ull >= (uint64_t)c->bucket_cap) {
        if (new_cap > (UINT32_MAX >> 1)) return false;
        new_cap <<= 1;
    }
    return ht_rehash(c, new_cap);
}

static void ht_insert(VstrCache *c, CacheNode *n) {
    uint32_t mask = c->bucket_cap - 1u;
    uint32_t idx = hash_key_u32(n->key) & mask;
    uint32_t first_tomb = UINT32_MAX;
    for (;;) {
        CacheNode *slot = c->buckets[idx];
        if (slot == CACHE_SLOT_EMPTY) {
            if (first_tomb != UINT32_MAX) {
                c->buckets[first_tomb] = n;
            } else {
                c->buckets[idx] = n;
                c->bucket_used++;
            }
            return;
        }
        if (slot == CACHE_SLOT_TOMB) {
            if (first_tomb == UINT32_MAX) first_tomb = idx;
        }
        idx = (idx + 1u) & mask;
    }
}

static void ht_remove(VstrCache *c, const CacheNode *n) {
    uint32_t mask = c->bucket_cap - 1u;
    uint32_t idx = hash_key_u32(n->key) & mask;
    for (;;) {
        CacheNode *slot = c->buckets[idx];
        if (slot == CACHE_SLOT_EMPTY) return;
        if (slot == n) {
            c->buckets[idx] = CACHE_SLOT_TOMB;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

static CacheNode *find_node(const VstrCache *c, uint64_t key) {
    uint32_t mask = c->bucket_cap - 1u;
    uint32_t idx = hash_key_u32(key) & mask;
    for (;;) {
        CacheNode *slot = c->buckets[idx];
        if (slot == CACHE_SLOT_EMPTY) return NULL;
        if (slot != CACHE_SLOT_TOMB && slot->key == key) return slot;
        idx = (idx + 1u) & mask;
    }
}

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

static void free_node(VstrCache *c, CacheNode *n) {
    ht_remove(c, n);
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
    c->buckets = (CacheNode **)calloc(CACHE_INIT_CAP, sizeof(CacheNode *));
    if (!c->buckets) {
        free(c);
        return NULL;
    }
    c->budget = budget_bytes;
    c->bucket_cap = CACHE_INIT_CAP;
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
    free(cache->buckets);
    free(cache);
}

VstrResult vstr_cache_put(VstrCache *cache, uint64_t key, void *data, size_t size, bool pin_now) {
    if (!cache || (!data && size > 0u)) return VSTR_ERR_INVALID_ARG;
    if (size > cache->budget) return VSTR_ERR_FULL;

    CacheNode *existing = find_node(cache, key);
    if (existing && existing->pins > 0u) return VSTR_ERR_BUSY;

    /* Check evictable capacity BEFORE modifying or evicting any cache entries */
    if (size > cache->budget - cache->pinned) {
        return VSTR_ERR_FULL;
    }

    CacheNode *n = (CacheNode *)calloc(1, sizeof(CacheNode));
    if (!n) return VSTR_ERR_NO_MEM;

    if (!ht_ensure_capacity(cache)) {
        free(n);
        return VSTR_ERR_NO_MEM;
    }

    /* All fallible steps succeeded; now safely remove existing & evict unpinned LRU */
    if (existing) {
        free_node(cache, existing);
    }
    while (size > cache->budget - cache->used) {
        if (!evict_one_lru(cache)) {
            free(n);
            return VSTR_ERR_FULL;
        }
    }

    n->key  = key;
    n->data = data;
    n->size = size;
    n->pins = pin_now ? 1u : 0u;
    push_front(cache, n);
    ht_insert(cache, n);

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
