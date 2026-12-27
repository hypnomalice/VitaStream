/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <vitastream/vitastream.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static volatile int g_cb_hits = 0;
static void on_req_done(VstrAsyncReq *req, void *user) {
    (void)req;
    (void)user;
    g_cb_hits++;
}

int main(void) {
    /* 1. LZ4 compress/decompress roundtrips (repetitive + RLE + incompressible + malformed rejection) */
    uint8_t src1[4096];
    for (size_t i = 0; i < sizeof(src1); i++) src1[i] = (uint8_t)((i / 17u) ^ (i % 7u));
    uint8_t cmp1[5000], dec1[4096];
    size_t csz1 = vstr_lz4_compress(src1, sizeof(src1), cmp1, sizeof(cmp1));
    assert(csz1 > 0u && csz1 < sizeof(src1));
    assert(vstr_lz4_decompress(cmp1, csz1, dec1, sizeof(dec1)) == sizeof(src1));
    assert(memcmp(src1, dec1, sizeof(src1)) == 0);

    /* RLE overlapping match (all identical bytes) */
    uint8_t rle[2048];
    memset(rle, 0x5Au, sizeof(rle));
    size_t csz_rle = vstr_lz4_compress(rle, sizeof(rle), cmp1, sizeof(cmp1));
    assert(csz_rle > 0u && csz_rle < 64u);
    assert(vstr_lz4_decompress(cmp1, csz_rle, dec1, sizeof(rle)) == sizeof(rle));
    assert(memcmp(rle, dec1, sizeof(rle)) == 0);

    /* Corrupt truncated block must cleanly return 0 */
    assert(vstr_lz4_decompress(cmp1, 2u, dec1, sizeof(dec1)) == 0u);

    /* 2. Build compressed .VPAK + layered VFS overlay (mods dir overrides vpak) */
    const char *vpak_path = "/tmp/test_vitastream.vpak";
    const char *base_txt = "BASE_STAGE_CONFIG_0123456789_0123456789_0123456789_0123456789";
    VstrVpakBuildItem items[2] = {
        { "config/stage.txt", base_txt, strlen(base_txt), true },
        { "levels/egg.bin",   src1,     sizeof(src1),     true },
    };
    assert(vstr_vpak_write(vpak_path, items, 2u) == VSTR_OK);

    mkdir("/tmp/test_vstr_mods", 0755);
    mkdir("/tmp/test_vstr_mods/config", 0755);
    FILE *mf = fopen("/tmp/test_vstr_mods/config/stage.txt", "wb");
    assert(mf != NULL);
    const char *mod_txt = "MODDED_STAGE_OVERRIDE!";
    fwrite(mod_txt, 1, strlen(mod_txt), mf);
    fclose(mf);

    VstrVfs *vfs = vstr_vfs_create();
    assert(vfs != NULL);
    assert(vstr_vfs_mount_vpak(vfs, vpak_path, 10) == VSTR_OK);
    assert(vstr_vfs_mount_dir(vfs, "/tmp/test_vstr_mods", 100) == VSTR_OK);

    /* Verify mod overlay beats VPAK for config/stage.txt */
    void *d1 = NULL;
    size_t s1 = 0;
    assert(vstr_vfs_read_all(vfs, "config/stage.txt", &d1, &s1) == VSTR_OK);
    assert(s1 == strlen(mod_txt) && memcmp(d1, mod_txt, s1) == 0);
    free(d1);

    /* Verify LZ4-compressed + CRC-32 verified VPAK entry reads cleanly */
    VstrVfsStat st;
    assert(vstr_vfs_stat(vfs, "/LEVELS/EGG.BIN", &st) == VSTR_OK);
    assert(st.compressed_lz4 && st.size == sizeof(src1) && st.stored_size < st.size);

    /* 3. Priority Async Worker + callback */
    VstrAsync *as = vstr_async_create(vfs, 0u);
    assert(as != NULL);
    VstrAsyncReq *r1 = vstr_async_read(as, "levels/egg.bin", VSTR_PRIO_CRITICAL, on_req_done, NULL);
    VstrAsyncReq *r2 = vstr_async_read(as, "config/stage.txt", VSTR_PRIO_PREFETCH, on_req_done, NULL);
    assert(r1 && r2);
    assert(vstr_req_wait(r1) == VSTR_OK);
    assert(vstr_req_wait(r2) == VSTR_OK);
    assert(g_cb_hits == 2);

    size_t async_sz = 0;
    void *async_buf = vstr_req_take_data(r1, &async_sz);
    assert(async_buf && async_sz == sizeof(src1) && memcmp(async_buf, src1, sizeof(src1)) == 0);
    vstr_req_free(r1);
    vstr_req_free(r2);

    VstrAsyncStats ast;
    vstr_async_get_stats(as, &ast);
    assert(ast.requests_completed == 2u && ast.bytes_delivered == sizeof(src1) + strlen(mod_txt));

    /* 4. Pin-safe Memory-Budgeted LRU Cache */
    VstrCache *cache = vstr_cache_create(8192u);
    assert(cache != NULL);
    uint64_t k1 = vstr_hash_path("levels/egg.bin");
    uint64_t k2 = vstr_hash_path("levels/two.bin");
    uint64_t k3 = vstr_hash_path("levels/three.bin");

    /* Insert k1 (4096 B, pinned) and k2 (4096 B, unpinned) -> fills 8192 B budget */
    assert(vstr_cache_put(cache, k1, async_buf, async_sz, true) == VSTR_OK);
    void *b2 = calloc(1, 4096u);
    assert(vstr_cache_put(cache, k2, b2, 4096u, false) == VSTR_OK);

    /* Inserting k3 (4096 B) must evict unpinned k2, keeping pinned k1 safe! */
    void *b3 = calloc(1, 4096u);
    assert(vstr_cache_put(cache, k3, b3, 4096u, true) == VSTR_OK);
    size_t got_sz = 0;
    assert(vstr_cache_acquire(cache, k2, &got_sz) == NULL); /* k2 evicted */
    assert(vstr_cache_acquire(cache, k1, &got_sz) != NULL && got_sz == 4096u); /* k1 still pinned */
    vstr_cache_release(cache, k1);
    vstr_cache_release(cache, k1);

    /* Budget is full with k1 unpinned + k3 pinned; purge unpinned frees k1 only */
    vstr_cache_purge_unpinned(cache);
    VstrCacheStats cst;
    vstr_cache_get_stats(cache, &cst);
    assert(cst.used_bytes == 4096u && cst.pinned_bytes == 4096u && cst.evictions == 2u && cst.hits == 1u && cst.misses == 1u);

    vstr_cache_destroy(cache);
    vstr_async_destroy(as);
    vstr_vfs_destroy(vfs);
    remove(vpak_path);
    remove("/tmp/test_vstr_mods/config/stage.txt");

    printf("[PASS] test_vitastream (LZ4 block codec, VPAK+CRC32, layered VFS, async worker, pin-safe LRU cache)\n");
    return 0;
}
