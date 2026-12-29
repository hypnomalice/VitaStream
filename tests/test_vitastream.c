/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <vitastream/vitastream.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int g_cb_hits = 0;
static void on_req_done(VstrAsyncReq *req, void *user) {
    (void)req;
    (void)user;
    __atomic_fetch_add(&g_cb_hits, 1, __ATOMIC_SEQ_CST);
}

static const char *get_tmp_dir(void) {
    const char *t = getenv("TMPDIR");
    if (!t || !t[0]) t = getenv("TEMP");
    if (!t || !t[0]) t = getenv("TMP");
    if (!t || !t[0]) t = "/tmp";
    return t;
}

static void *crc_worker(void *arg) {
    uint32_t *out = (uint32_t *)arg;
    const char *msg = "123456789";
    uint32_t c = 0u;
    for (int i = 0; i < 1000; ++i) {
        c = vstr_crc32(msg, 9u);
    }
    *out = c;
    return NULL;
}

int main(void) {
    /* 0. Concurrent Slicing-by-4 CRC-32 check vector ("123456789" -> 0xCBF43926 + long buffers) */
    {
        pthread_t th[4];
        uint32_t res[4] = {0};
        for (int i = 0; i < 4; ++i) assert(pthread_create(&th[i], NULL, crc_worker, &res[i]) == 0);
        for (int i = 0; i < 4; ++i) pthread_join(th[i], NULL);
        for (int i = 0; i < 4; ++i) assert(res[i] == 0xCBF43926u);

        /* Verify Slicing-by-4 against reference byte-wise CRC across lengths 0..67 */
        uint8_t cbuf[68];
        for (size_t i = 0; i < sizeof(cbuf); ++i) cbuf[i] = (uint8_t)(i * 131u + 7u);
        for (size_t n = 0; n <= sizeof(cbuf); ++n) {
            uint32_t ref = 0xFFFFFFFFu;
            for (size_t i = 0; i < n; ++i) {
                ref ^= cbuf[i];
                for (int b = 0; b < 8; ++b) ref = (ref >> 1) ^ (0xEDB88320u & (0u - (ref & 1u)));
            }
            ref = ~ref;
            assert(vstr_crc32(cbuf, n) == ref);
        }
    }

    /* 1. LZ4 compress/decompress roundtrips (repetitive + RLE + overlap offsets 2/3/5 + wild-copy) */
    uint8_t src1[4096];
    for (size_t i = 0; i < sizeof(src1); i++) src1[i] = (uint8_t)((i / 17u) ^ (i % 7u));
    uint8_t cmp1[5000], dec1[4096];
    size_t csz1 = vstr_lz4_compress(src1, sizeof(src1), cmp1, sizeof(cmp1));
    assert(csz1 > 0u && csz1 < sizeof(src1));
    assert(vstr_lz4_decompress(cmp1, csz1, dec1, sizeof(dec1)) == sizeof(src1));
    assert(memcmp(src1, dec1, sizeof(src1)) == 0);

    /* Overlapping patterns with periods 2, 3, 5, 7 (exercises fast overlap expansion) */
    const size_t periods[4] = { 2u, 3u, 5u, 7u };
    for (size_t pi = 0; pi < 4u; ++pi) {
        uint8_t pat[1024];
        size_t per = periods[pi];
        for (size_t i = 0; i < sizeof(pat); ++i) pat[i] = (uint8_t)('A' + (i % per));
        size_t csz_p = vstr_lz4_compress(pat, sizeof(pat), cmp1, sizeof(cmp1));
        assert(csz_p > 0u && csz_p < 128u);
        assert(vstr_lz4_decompress(cmp1, csz_p, dec1, sizeof(pat)) == sizeof(pat));
        assert(memcmp(pat, dec1, sizeof(pat)) == 0);
    }

    /* RLE overlapping match (all identical bytes, exercises offset==1 memset fast path) */
    uint8_t rle[2048];
    memset(rle, 0x5Au, sizeof(rle));
    size_t csz_rle = vstr_lz4_compress(rle, sizeof(rle), cmp1, sizeof(cmp1));
    assert(csz_rle > 0u && csz_rle < 64u);
    assert(vstr_lz4_decompress(cmp1, csz_rle, dec1, sizeof(rle)) == sizeof(rle));
    assert(memcmp(rle, dec1, sizeof(rle)) == 0);

    /* Corrupt truncated block & crafted 0xFF length stream must cleanly return 0 */
    assert(vstr_lz4_decompress(cmp1, 2u, dec1, sizeof(dec1)) == 0u);
    uint8_t crafted_ff[32];
    memset(crafted_ff, 0xFF, sizeof(crafted_ff));
    crafted_ff[0] = 0xF0u;
    assert(vstr_lz4_decompress(crafted_ff, sizeof(crafted_ff), dec1, sizeof(dec1)) == 0u);

    /* 2. Build compressed .VPAK + layered VFS overlay (mods dir overrides vpak) */
    const char *tmp = get_tmp_dir();
    char vpak_path[256], mods_dir[256], mods_cfg_dir[288], mods_file[320];
    snprintf(vpak_path, sizeof(vpak_path), "%s/test_vitastream.vpak", tmp);
    snprintf(mods_dir, sizeof(mods_dir), "%s/test_vstr_mods", tmp);
    snprintf(mods_cfg_dir, sizeof(mods_cfg_dir), "%s/config", mods_dir);
    snprintf(mods_file, sizeof(mods_file), "%s/stage.txt", mods_cfg_dir);

    /* Reject NULL data with non-zero size in vstr_vpak_write */
    VstrVpakBuildItem bad_item = { "bad.bin", NULL, 16u, false };
    assert(vstr_vpak_write(vpak_path, &bad_item, 1u) == VSTR_ERR_INVALID_ARG);

    const char *base_txt = "BASE_STAGE_CONFIG_0123456789_0123456789_0123456789_0123456789";
    VstrVpakBuildItem items[2] = {
        { "config/stage.txt", base_txt, strlen(base_txt), true },
        { "levels/egg.bin",   src1,     sizeof(src1),     true },
    };
    assert(vstr_vpak_write(vpak_path, items, 2u) == VSTR_OK);

    mkdir(mods_dir, 0755);
    mkdir(mods_cfg_dir, 0755);
    FILE *mf = fopen(mods_file, "wb");
    assert(mf != NULL);
    const char *mod_txt = "MODDED_STAGE_OVERRIDE!";
    fwrite(mod_txt, 1, strlen(mod_txt), mf);
    fclose(mf);

    VstrVfs *vfs = vstr_vfs_create();
    assert(vfs != NULL);
    assert(vstr_vfs_mount_vpak(vfs, vpak_path, 10) == VSTR_OK);
    assert(vstr_vfs_mount_dir(vfs, mods_dir, 100) == VSTR_OK);

    /* Verify mod overlay beats VPAK for config/stage.txt and stat() works on MOUNT_DIR */
    VstrVfsStat st_mod;
    assert(vstr_vfs_stat(vfs, "config/stage.txt", &st_mod) == VSTR_OK);
    assert(st_mod.size == strlen(mod_txt) && !st_mod.compressed_lz4 && st_mod.mount_priority == 100);

    void *d1 = NULL;
    size_t s1 = 0;
    assert(vstr_vfs_read_all(vfs, "config/stage.txt", &d1, &s1) == VSTR_OK);
    assert(s1 == strlen(mod_txt) && memcmp(d1, mod_txt, s1) == 0);
    free(d1);

    /* Verify LZ4-compressed VPAK entry reads cleanly (default verify_crc=false & opt-in true) */
    assert(!vstr_vfs_get_verify_crc(vfs));
    VstrVfsStat st;
    assert(vstr_vfs_stat(vfs, "/LEVELS/EGG.BIN", &st) == VSTR_OK);
    assert(st.compressed_lz4 && st.size == sizeof(src1) && st.stored_size < st.size);
    vstr_vfs_set_verify_crc(vfs, true);
    assert(vstr_vfs_get_verify_crc(vfs));
    void *d_crc = NULL;
    size_t s_crc = 0u;
    assert(vstr_vfs_read_all(vfs, "/LEVELS/EGG.BIN", &d_crc, &s_crc) == VSTR_OK);
    assert(s_crc == sizeof(src1) && memcmp(d_crc, src1, sizeof(src1)) == 0);
    free(d_crc);
    vstr_vfs_set_verify_crc(vfs, false);

    /* 3. Priority Async Worker + callback ordering + cancel safety */
    VstrAsync *as = vstr_async_create(vfs, 0u);
    assert(as != NULL);
    VstrAsyncReq *r1 = vstr_async_read(as, "levels/egg.bin", VSTR_PRIO_CRITICAL, on_req_done, NULL);
    VstrAsyncReq *r2 = vstr_async_read(as, "config/stage.txt", VSTR_PRIO_PREFETCH, on_req_done, NULL);
    assert(r1 && r2);
    assert(vstr_req_wait(r1) == VSTR_OK);
    assert(vstr_req_wait(r2) == VSTR_OK);
    /* Callback MUST have already run before vstr_req_wait returned */
    assert(__atomic_load_n(&g_cb_hits, __ATOMIC_SEQ_CST) == 2);

    size_t async_sz = 0;
    void *async_buf = vstr_req_take_data(r1, &async_sz);
    assert(async_buf && async_sz == sizeof(src1) && memcmp(async_buf, src1, sizeof(src1)) == 0);
    vstr_req_free(r1);
    vstr_req_free(r2);

    /* Rapid queue + cancel + immediate free stress (verifies no UAF/race) */
    for (int iter = 0; iter < 32; ++iter) {
        VstrAsyncReq *rc = vstr_async_read(as, "levels/egg.bin", VSTR_PRIO_PREFETCH, on_req_done, NULL);
        assert(rc != NULL);
        VstrResult cr = vstr_req_cancel(rc);
        if (cr == VSTR_OK) {
            assert(vstr_req_state(rc) == VSTR_REQ_CANCELED);
            assert(vstr_req_wait(rc) == VSTR_ERR_CANCELED);
        } else {
            VstrResult wr = vstr_req_wait(rc);
            assert(wr == VSTR_OK || wr == VSTR_ERR_CANCELED);
        }
        vstr_req_free(rc);
    }

    VstrAsyncStats ast;
    vstr_async_get_stats(as, &ast);
    assert(ast.requests_completed + ast.requests_canceled == 34u);
    assert(ast.bytes_delivered >= sizeof(src1) + strlen(mod_txt));

    /* 4. Pin-safe Memory-Budgeted LRU Cache (including non-destructive put failure & hash rehash) */
    VstrCache *cache = vstr_cache_create(8192u);
    assert(cache != NULL);
    uint64_t k1 = vstr_hash_path("levels/egg.bin");
    uint64_t k2 = vstr_hash_path("levels/two.bin");
    uint64_t k3 = vstr_hash_path("levels/three.bin");

    /* Insert k1 (4096 B, pinned) and k2 (4096 B, unpinned) -> fills 8192 B budget */
    assert(vstr_cache_put(cache, k1, async_buf, async_sz, true) == VSTR_OK);
    void *b2 = calloc(1, 4096u);
    assert(vstr_cache_put(cache, k2, b2, 4096u, false) == VSTR_OK);

    /* Non-destructive failure: trying to insert 5000 B while 4096 B is pinned must NOT evict k2! */
    void *too_big = calloc(1, 5000u);
    assert(vstr_cache_put(cache, 0x9999ull, too_big, 5000u, false) == VSTR_ERR_FULL);
    free(too_big);
    size_t got_sz = 0;
    assert(vstr_cache_acquire(cache, k2, &got_sz) != NULL && got_sz == 4096u);
    vstr_cache_release(cache, k2);

    /* Inserting k3 (4096 B) must evict unpinned k2, keeping pinned k1 safe! */
    void *b3 = calloc(1, 4096u);
    assert(vstr_cache_put(cache, k3, b3, 4096u, true) == VSTR_OK);
    assert(vstr_cache_acquire(cache, k2, &got_sz) == NULL); /* k2 evicted */
    assert(vstr_cache_acquire(cache, k1, &got_sz) != NULL && got_sz == 4096u); /* k1 still pinned */
    vstr_cache_release(cache, k1);
    vstr_cache_release(cache, k1);

    /* Budget is full with k1 unpinned + k3 pinned; purge unpinned frees k1 only */
    vstr_cache_purge_unpinned(cache);
    VstrCacheStats cst;
    vstr_cache_get_stats(cache, &cst);
    assert(cst.used_bytes == 4096u && cst.pinned_bytes == 4096u && cst.evictions == 2u && cst.hits == 2u && cst.misses == 1u);

    /* Hash table resize & O(1) lookup stress (>100 entries) */
    VstrCache *c2 = vstr_cache_create(65536u);
    assert(c2 != NULL);
    for (uint64_t i = 1; i <= 150u; ++i) {
        void *p = malloc(128u);
        assert(p != NULL);
        memset(p, (int)(i & 0xFFu), 128u);
        assert(vstr_cache_put(c2, i, p, 128u, false) == VSTR_OK);
    }
    for (uint64_t i = 1; i <= 150u; ++i) {
        const uint8_t *p = (const uint8_t *)vstr_cache_acquire(c2, i, &got_sz);
        assert(p != NULL && got_sz == 128u && p[0] == (uint8_t)(i & 0xFFu));
        vstr_cache_release(c2, i);
    }
    vstr_cache_destroy(c2);

    vstr_cache_destroy(cache);
    vstr_async_destroy(as);
    vstr_vfs_destroy(vfs);
    remove(vpak_path);
    remove(mods_file);

    printf("[PASS] test_vitastream (LZ4 block codec, VPAK+CRC32, layered VFS, async worker, pin-safe LRU cache)\n");
    return 0;
}
