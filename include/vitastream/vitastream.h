/* SPDX-License-Identifier: MIT */
#ifndef VITASTREAM_H
#define VITASTREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VITASTREAM_VERSION_MAJOR 1
#define VITASTREAM_VERSION_MINOR 0
#define VITASTREAM_VERSION_PATCH 0

#define VSTR_VPAK_MAGIC 0x4B415056u /* 'VPAK' little-endian */
#define VSTR_VPAK_FLAG_LZ4 0x01u

typedef enum VstrResult {
    VSTR_OK               =  0,
    VSTR_ERR_INVALID_ARG  = -1,
    VSTR_ERR_NO_MEM       = -2,
    VSTR_ERR_IO           = -3,
    VSTR_ERR_NOT_FOUND    = -4,
    VSTR_ERR_BAD_FORMAT   = -5,
    VSTR_ERR_CORRUPT      = -6,
    VSTR_ERR_CANCELED     = -7,
    VSTR_ERR_BUSY         = -8,
    VSTR_ERR_FULL         = -9,
} VstrResult;

/* =========================================================================
 * Hashing, CRC-32 & Clean-Room LZ4 Block Codec
 * ========================================================================= */

/** FNV-1a 64-bit hash of a normalized lowercase VFS path. */
uint64_t vstr_hash_path(const char *path);

/** Standard IEEE 802.3 CRC-32 checksum. */
uint32_t vstr_crc32(const void *data, size_t len);

/** Worst-case compressed byte bound for `vstr_lz4_compress`. */
size_t   vstr_lz4_compress_bound(size_t src_len);

/** Compress `src` into standard LZ4 block format. Returns compressed size or 0 on error. */
size_t   vstr_lz4_compress(const void *src, size_t src_len, void *dst, size_t dst_cap);

/** Decompress a standard LZ4 block with strict bounds checking. Returns output size or 0 on error. */
size_t   vstr_lz4_decompress(const void *src, size_t src_len, void *dst, size_t dst_cap);

/* =========================================================================
 * Layered Virtual Filesystem (VFS) + .VPAK Indexed Archives
 * ========================================================================= */

typedef struct VstrVfs VstrVfs;

typedef struct VstrVfsStat {
    uint32_t size;
    uint32_t stored_size;
    uint32_t crc32;
    bool     compressed_lz4;
    int32_t  mount_priority;
} VstrVfsStat;

/** Create/destroy a layered virtual filesystem (higher priority overlays lower). */
VstrVfs   *vstr_vfs_create(void);
void       vstr_vfs_destroy(VstrVfs *vfs);

/** Mount a host/Vita directory at `priority` (e.g. mods=100, base=10, app0=0). */
VstrResult vstr_vfs_mount_dir(VstrVfs *vfs, const char *dir_path, int32_t priority);

/** Mount a `.vpak` indexed archive (O(log N) lookup, optional LZ4 + CRC-32 verification). */
VstrResult vstr_vfs_mount_vpak(VstrVfs *vfs, const char *vpak_path, int32_t priority);

/** Enable or disable runtime CRC-32 verification on VPAK reads (default: false for trusted local VPAKs). */
void       vstr_vfs_set_verify_crc(VstrVfs *vfs, bool enable);
bool       vstr_vfs_get_verify_crc(const VstrVfs *vfs);

/** Check existence, inspect metadata, or read an entire virtual file (transparently LZ4-decompresses). */
bool       vstr_vfs_exists(const VstrVfs *vfs, const char *virtual_path);
VstrResult vstr_vfs_stat(const VstrVfs *vfs, const char *virtual_path, VstrVfsStat *out_stat);

/** Read entire file into a newly `malloc`'d buffer (`*out_data`, `*out_size`). Caller calls `free()`. */
VstrResult vstr_vfs_read_all(const VstrVfs *vfs, const char *virtual_path,
                             void **out_data, size_t *out_size);

/** Build a `.vpak` archive in C from an array of in-memory files (handy for tests & tools). */
typedef struct VstrVpakBuildItem {
    const char *virtual_path;
    const void *data;
    size_t      size;
    bool        compress_lz4;
} VstrVpakBuildItem;

VstrResult vstr_vpak_write(const char *out_vpak_path, const VstrVpakBuildItem *items, uint32_t count);

/* =========================================================================
 * Dedicated Priority Async I/O & Decompression Worker Thread
 * ========================================================================= */

typedef enum VstrPriority {
    VSTR_PRIO_PREFETCH = 0,
    VSTR_PRIO_NORMAL   = 1,
    VSTR_PRIO_CRITICAL = 2,
} VstrPriority;

typedef enum VstrReqState {
    VSTR_REQ_PENDING  = 0,
    VSTR_REQ_RUNNING  = 1,
    VSTR_REQ_DONE     = 2,
    VSTR_REQ_ERROR    = -1,
    VSTR_REQ_CANCELED = -2,
} VstrReqState;

typedef struct VstrAsync    VstrAsync;
typedef struct VstrAsyncReq VstrAsyncReq;
typedef void (*VstrAsyncCallback)(VstrAsyncReq *req, void *user);

typedef struct VstrAsyncStats {
    uint64_t requests_completed;
    uint64_t requests_canceled;
    uint64_t requests_failed;
    uint64_t bytes_delivered;
    uint64_t total_usec;
    uint32_t queued_now;
} VstrAsyncStats;

/** Start/stop background async streaming worker attached to `vfs`. */
VstrAsync    *vstr_async_create(VstrVfs *vfs, uint32_t worker_stack_bytes);
void          vstr_async_destroy(VstrAsync *as);

/** Enqueue an asynchronous read (+ optional LZ4 decompression) with priority. */
VstrAsyncReq *vstr_async_read(VstrAsync *as, const char *virtual_path,
                              VstrPriority prio, VstrAsyncCallback cb, void *user);

/** Poll status, cancel pending request, wait for completion, take buffer ownership, and free. */
VstrReqState  vstr_req_state(const VstrAsyncReq *req);
VstrResult    vstr_req_cancel(VstrAsyncReq *req);
VstrResult    vstr_req_wait(VstrAsyncReq *req);
void         *vstr_req_take_data(VstrAsyncReq *req, size_t *out_size);
void          vstr_req_free(VstrAsyncReq *req);

void          vstr_async_get_stats(const VstrAsync *as, VstrAsyncStats *out_stats);

/* =========================================================================
 * Memory-Budgeted Pin-Safe LRU Streaming Cache
 * ========================================================================= */

typedef struct VstrCache VstrCache;

typedef struct VstrCacheStats {
    size_t   budget_bytes;
    size_t   used_bytes;
    size_t   pinned_bytes;
    uint32_t entry_count;
    uint64_t hits;
    uint64_t misses;
    uint64_t evictions;
} VstrCacheStats;

/** Create an LRU cache capped at `budget_bytes` (e.g. 16 MiB on PS Vita). */
VstrCache  *vstr_cache_create(size_t budget_bytes);
void        vstr_cache_destroy(VstrCache *cache);

/**
 * Insert `key` -> `data` (`size` bytes) taking ownership of `malloc`'d `data` (freed on eviction).
 * Evicts unpinned LRU entries to stay within budget. If `pin_now` is true, starts with refcount=1.
 */
VstrResult  vstr_cache_put(VstrCache *cache, uint64_t key, void *data, size_t size, bool pin_now);

/** Look up `key`, bump to MRU, increment pin count, and return pointer (`NULL` on miss). */
const void *vstr_cache_acquire(VstrCache *cache, uint64_t key, size_t *out_size);

/** Decrement pin count for `key` so it becomes eligible for LRU eviction when refcount reaches 0. */
void        vstr_cache_release(VstrCache *cache, uint64_t key);

/** Explicitly remove an unpinned entry or flush all unpinned entries. */
bool        vstr_cache_evict_key(VstrCache *cache, uint64_t key);
void        vstr_cache_purge_unpinned(VstrCache *cache);
void        vstr_cache_get_stats(const VstrCache *cache, VstrCacheStats *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* VITASTREAM_H */
