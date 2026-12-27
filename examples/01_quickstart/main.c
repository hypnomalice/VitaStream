/* SPDX-License-Identifier: MIT */
/* VitaStream quickstart: layered VFS (mods over base.vpak), async LZ4 load, and 16 MiB LRU cache. */
#include <vitastream/vitastream.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    VstrVfs *vfs = vstr_vfs_create();
    vstr_vfs_mount_vpak(vfs, "ux0:data/GAME/base.vpak", 10);
    vstr_vfs_mount_dir(vfs,  "ux0:data/GAME/mods", 100);

    VstrAsync *as = vstr_async_create(vfs, 65536u);
    VstrCache *cache = vstr_cache_create(16u * 1024u * 1024u);

    VstrAsyncReq *req = vstr_async_read(as, "stages/stage01.bin", VSTR_PRIO_CRITICAL, NULL, NULL);
    if (req && vstr_req_wait(req) == VSTR_OK) {
        size_t sz = 0;
        void *data = vstr_req_take_data(req, &sz);
        uint64_t key = vstr_hash_path("stages/stage01.bin");
        if (vstr_cache_put(cache, key, data, sz, true) == VSTR_OK) {
            printf("Streamed & cached stage01.bin (%zu bytes)\n", sz);
            vstr_cache_release(cache, key);
        } else {
            free(data);
        }
    }
    vstr_req_free(req);

    vstr_cache_destroy(cache);
    vstr_async_destroy(as);
    vstr_vfs_destroy(vfs);
    return 0;
}
