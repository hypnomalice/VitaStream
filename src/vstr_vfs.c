/* SPDX-License-Identifier: MIT */
#include <vitastream/vitastream.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
#include <psp2/kernel/threadmgr.h>
typedef SceKernelLwMutexWork VfsIoMtx;
static void vfs_io_mtx_init(VfsIoMtx *m)    { sceKernelCreateLwMutex(m, "vstr_vfs", 0, 0, NULL); }
static void vfs_io_mtx_destroy(VfsIoMtx *m) { sceKernelDeleteLwMutex(m); }
static void vfs_io_mtx_lock(VfsIoMtx *m)    { sceKernelLockLwMutex(m, 1, NULL); }
static void vfs_io_mtx_unlock(VfsIoMtx *m)  { sceKernelUnlockLwMutex(m, 1); }
#else
#include <pthread.h>
typedef pthread_mutex_t VfsIoMtx;
static void vfs_io_mtx_init(VfsIoMtx *m)    { pthread_mutex_init(m, NULL); }
static void vfs_io_mtx_destroy(VfsIoMtx *m) { pthread_mutex_destroy(m); }
static void vfs_io_mtx_lock(VfsIoMtx *m)    { pthread_mutex_lock(m); }
static void vfs_io_mtx_unlock(VfsIoMtx *m)  { pthread_mutex_unlock(m); }
#endif

typedef struct VpakDiskEntry {
    uint64_t hash;
    uint64_t data_off;
    uint32_t raw_size;
    uint32_t stored_size;
    uint32_t crc32;
    uint32_t flags;
} VpakDiskEntry;

typedef enum MountKind {
    MOUNT_DIR  = 0,
    MOUNT_VPAK = 1,
} MountKind;

typedef struct VfsMount {
    MountKind      kind;
    int32_t        priority;
    char           path[384];
    FILE          *vpak_fp;
    VpakDiskEntry *entries;
    uint32_t       entry_count;
} VfsMount;

struct VstrVfs {
    VfsMount *mounts;
    uint32_t  mount_count;
    uint32_t  mount_cap;
    VfsIoMtx  io_mtx;
};

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p) {
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_le64(uint8_t *p, uint64_t v) {
    wr_le32(p, (uint32_t)(v & 0xFFFFFFFFull));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

static int cmp_mounts_desc(const void *a, const void *b) {
    const VfsMount *ma = (const VfsMount *)a;
    const VfsMount *mb = (const VfsMount *)b;
    if (ma->priority > mb->priority) return -1;
    if (ma->priority < mb->priority) return  1;
    return 0;
}

static int cmp_entries_hash(const void *a, const void *b) {
    const VpakDiskEntry *ea = (const VpakDiskEntry *)a;
    const VpakDiskEntry *eb = (const VpakDiskEntry *)b;
    if (ea->hash < eb->hash) return -1;
    if (ea->hash > eb->hash) return  1;
    return 0;
}

VstrVfs *vstr_vfs_create(void) {
    VstrVfs *vfs = (VstrVfs *)calloc(1, sizeof(VstrVfs));
    if (vfs) vfs_io_mtx_init(&vfs->io_mtx);
    return vfs;
}

void vstr_vfs_destroy(VstrVfs *vfs) {
    if (!vfs) return;
    for (uint32_t i = 0; i < vfs->mount_count; i++) {
        if (vfs->mounts[i].vpak_fp) fclose(vfs->mounts[i].vpak_fp);
        free(vfs->mounts[i].entries);
    }
    free(vfs->mounts);
    vfs_io_mtx_destroy(&vfs->io_mtx);
    free(vfs);
}

static VstrResult vfs_add_mount(VstrVfs *vfs, const VfsMount *m) {
    if (vfs->mount_count >= vfs->mount_cap) {
        uint32_t ncap = vfs->mount_cap ? vfs->mount_cap * 2u : 8u;
        VfsMount *nm = (VfsMount *)realloc(vfs->mounts, (size_t)ncap * sizeof(VfsMount));
        if (!nm) return VSTR_ERR_NO_MEM;
        vfs->mounts = nm;
        vfs->mount_cap = ncap;
    }
    vfs->mounts[vfs->mount_count++] = *m;
    qsort(vfs->mounts, vfs->mount_count, sizeof(VfsMount), cmp_mounts_desc);
    return VSTR_OK;
}

VstrResult vstr_vfs_mount_dir(VstrVfs *vfs, const char *dir_path, int32_t priority) {
    if (!vfs || !dir_path || !dir_path[0]) return VSTR_ERR_INVALID_ARG;
    VfsMount m;
    memset(&m, 0, sizeof(m));
    m.kind = MOUNT_DIR;
    m.priority = priority;
    snprintf(m.path, sizeof(m.path), "%s", dir_path);
    size_t len = strlen(m.path);
    while (len > 1 && (m.path[len - 1] == '/' || m.path[len - 1] == '\\')) {
        m.path[--len] = '\0';
    }
    return vfs_add_mount(vfs, &m);
}

VstrResult vstr_vfs_mount_vpak(VstrVfs *vfs, const char *vpak_path, int32_t priority) {
    if (!vfs || !vpak_path || !vpak_path[0]) return VSTR_ERR_INVALID_ARG;
    FILE *fp = fopen(vpak_path, "rb");
    if (!fp) return VSTR_ERR_IO;

    uint8_t hdr[16];
    if (fread(hdr, 1, 16, fp) != 16) {
        fclose(fp);
        return VSTR_ERR_BAD_FORMAT;
    }
    uint32_t magic   = rd_le32(hdr + 0);
    uint32_t version = rd_le32(hdr + 4);
    uint32_t count   = rd_le32(hdr + 8);
    if (magic != VSTR_VPAK_MAGIC || version != 1u || count > 262144u) {
        fclose(fp);
        return VSTR_ERR_BAD_FORMAT;
    }

    VpakDiskEntry *ents = (VpakDiskEntry *)calloc(count ? count : 1u, sizeof(VpakDiskEntry));
    if (!ents) {
        fclose(fp);
        return VSTR_ERR_NO_MEM;
    }

    uint8_t rec[32];
    for (uint32_t i = 0; i < count; i++) {
        if (fread(rec, 1, 32, fp) != 32) {
            free(ents);
            fclose(fp);
            return VSTR_ERR_BAD_FORMAT;
        }
        ents[i].hash        = rd_le64(rec + 0);
        ents[i].data_off    = rd_le64(rec + 8);
        ents[i].raw_size    = rd_le32(rec + 16);
        ents[i].stored_size = rd_le32(rec + 20);
        ents[i].crc32       = rd_le32(rec + 24);
        ents[i].flags       = rd_le32(rec + 28);
    }
    setvbuf(fp, NULL, _IOFBF, 32768);
    qsort(ents, count, sizeof(VpakDiskEntry), cmp_entries_hash);

    VfsMount m;
    memset(&m, 0, sizeof(m));
    m.kind = MOUNT_VPAK;
    m.priority = priority;
    snprintf(m.path, sizeof(m.path), "%s", vpak_path);
    m.vpak_fp = fp;
    m.entries = ents;
    m.entry_count = count;
    VstrResult res = vfs_add_mount(vfs, &m);
    if (res != VSTR_OK) {
        fclose(fp);
        free(ents);
    }
    return res;
}

static const VpakDiskEntry *vpak_find(const VfsMount *m, uint64_t hash) {
    uint32_t lo = 0u, hi = m->entry_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        uint64_t mh = m->entries[mid].hash;
        if (mh == hash) return &m->entries[mid];
        if (mh < hash) lo = mid + 1u;
        else hi = mid;
    }
    return NULL;
}

static void build_dir_full_path(const char *root, const char *vpath, char *out, size_t out_sz) {
    while (*vpath == '/' || *vpath == '\\') vpath++;
    snprintf(out, out_sz, "%s/%s", root, vpath);
}

VstrResult vstr_vfs_stat(const VstrVfs *vfs, const char *virtual_path, VstrVfsStat *out_stat) {
    if (!vfs || !virtual_path || !virtual_path[0]) return VSTR_ERR_INVALID_ARG;
    uint64_t h = vstr_hash_path(virtual_path);

    for (uint32_t i = 0; i < vfs->mount_count; i++) {
        const VfsMount *m = &vfs->mounts[i];
        if (m->kind == MOUNT_VPAK) {
            const VpakDiskEntry *e = vpak_find(m, h);
            if (e) {
                if (out_stat) {
                    out_stat->size           = e->raw_size;
                    out_stat->stored_size    = e->stored_size;
                    out_stat->crc32          = e->crc32;
                    out_stat->compressed_lz4 = (e->flags & VSTR_VPAK_FLAG_LZ4) != 0u;
                    out_stat->mount_priority = m->priority;
                }
                return VSTR_OK;
            }
        } else {
            char full[640];
            build_dir_full_path(m->path, virtual_path, full, sizeof(full));
            FILE *fp = fopen(full, "rb");
            if (fp) {
                fseek(fp, 0, SEEK_END);
                long sz = ftell(fp);
                fclose(fp);
                if (sz >= 0) {
                    if (out_stat) {
                        out_stat->size           = (uint32_t)sz;
                        out_stat->stored_size    = (uint32_t)sz;
                        out_stat->crc32          = 0u;
                        out_stat->compressed_lz4 = false;
                        out_stat->mount_priority = m->priority;
                    }
                    return VSTR_OK;
                }
            }
        }
    }
    return VSTR_ERR_NOT_FOUND;
}

bool vstr_vfs_exists(const VstrVfs *vfs, const char *virtual_path) {
    return vstr_vfs_stat(vfs, virtual_path, NULL) == VSTR_OK;
}

VstrResult vstr_vfs_read_all(const VstrVfs *vfs, const char *virtual_path,
                             void **out_data, size_t *out_size) {
    if (!vfs || !virtual_path || !out_data || !out_size) return VSTR_ERR_INVALID_ARG;
    *out_data = NULL;
    *out_size = 0u;

    uint64_t h = vstr_hash_path(virtual_path);
    for (uint32_t i = 0; i < vfs->mount_count; i++) {
        const VfsMount *m = &vfs->mounts[i];
        if (m->kind == MOUNT_VPAK) {
            const VpakDiskEntry *e = vpak_find(m, h);
            if (!e) continue;

            uint8_t *stored = (uint8_t *)malloc(e->stored_size ? e->stored_size : 1u);
            if (!stored) return VSTR_ERR_NO_MEM;

            VstrVfs *mut_vfs = (VstrVfs *)vfs;
            vfs_io_mtx_lock(&mut_vfs->io_mtx);
            FILE *fp = m->vpak_fp;
            bool opened_temp = false;
            if (!fp) {
                fp = fopen(m->path, "rb");
                opened_temp = (fp != NULL);
            }
            bool io_ok = false;
            if (fp && fseek(fp, (long)e->data_off, SEEK_SET) == 0) {
                io_ok = (e->stored_size == 0u ||
                         fread(stored, 1, e->stored_size, fp) == e->stored_size);
            }
            if (opened_temp) fclose(fp);
            vfs_io_mtx_unlock(&mut_vfs->io_mtx);

            if (!io_ok) {
                free(stored);
                return VSTR_ERR_IO;
            }

            uint8_t *final_buf = stored;
            if (e->flags & VSTR_VPAK_FLAG_LZ4) {
                final_buf = (uint8_t *)malloc(e->raw_size ? e->raw_size : 1u);
                if (!final_buf) {
                    free(stored);
                    return VSTR_ERR_NO_MEM;
                }
                size_t dec = vstr_lz4_decompress(stored, e->stored_size, final_buf, e->raw_size);
                free(stored);
                if (dec != e->raw_size) {
                    free(final_buf);
                    return VSTR_ERR_CORRUPT;
                }
            }

            if (vstr_crc32(final_buf, e->raw_size) != e->crc32) {
                free(final_buf);
                return VSTR_ERR_CORRUPT;
            }

            *out_data = final_buf;
            *out_size = e->raw_size;
            return VSTR_OK;
        } else {
            char full[640];
            build_dir_full_path(m->path, virtual_path, full, sizeof(full));
            FILE *fp = fopen(full, "rb");
            if (!fp) continue;
            fseek(fp, 0, SEEK_END);
            long sz = ftell(fp);
            if (sz < 0) {
                fclose(fp);
                return VSTR_ERR_IO;
            }
            rewind(fp);
            uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
            if (!buf) {
                fclose(fp);
                return VSTR_ERR_NO_MEM;
            }
            if (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
                free(buf);
                fclose(fp);
                return VSTR_ERR_IO;
            }
            fclose(fp);
            buf[sz] = 0;
            *out_data = buf;
            *out_size = (size_t)sz;
            return VSTR_OK;
        }
    }
    return VSTR_ERR_NOT_FOUND;
}

typedef struct BuildEntry {
    VpakDiskEntry meta;
    uint8_t      *payload;
} BuildEntry;

static int cmp_build_entries(const void *a, const void *b) {
    const BuildEntry *ea = (const BuildEntry *)a;
    const BuildEntry *eb = (const BuildEntry *)b;
    if (ea->meta.hash < eb->meta.hash) return -1;
    if (ea->meta.hash > eb->meta.hash) return  1;
    return 0;
}

VstrResult vstr_vpak_write(const char *out_vpak_path, const VstrVpakBuildItem *items, uint32_t count) {
    if (!out_vpak_path || (!items && count > 0u)) return VSTR_ERR_INVALID_ARG;
    BuildEntry *be = (BuildEntry *)calloc(count ? count : 1u, sizeof(BuildEntry));
    if (!be) return VSTR_ERR_NO_MEM;

    for (uint32_t i = 0; i < count; i++) {
        be[i].meta.hash = vstr_hash_path(items[i].virtual_path);
        be[i].meta.raw_size = (uint32_t)items[i].size;
        be[i].meta.crc32 = vstr_crc32(items[i].data, items[i].size);

        bool compressed = false;
        if (items[i].compress_lz4 && items[i].size > 16u) {
            size_t bound = vstr_lz4_compress_bound(items[i].size);
            uint8_t *cbuf = (uint8_t *)malloc(bound);
            if (cbuf) {
                size_t csz = vstr_lz4_compress(items[i].data, items[i].size, cbuf, bound);
                if (csz > 0u && csz < items[i].size) {
                    be[i].payload = cbuf;
                    be[i].meta.stored_size = (uint32_t)csz;
                    be[i].meta.flags = VSTR_VPAK_FLAG_LZ4;
                    compressed = true;
                } else {
                    free(cbuf);
                }
            }
        }
        if (!compressed) {
            be[i].payload = (uint8_t *)malloc(items[i].size ? items[i].size : 1u);
            if (!be[i].payload) {
                for (uint32_t j = 0; j < i; j++) free(be[j].payload);
                free(be);
                return VSTR_ERR_NO_MEM;
            }
            if (items[i].size > 0u) memcpy(be[i].payload, items[i].data, items[i].size);
            be[i].meta.stored_size = (uint32_t)items[i].size;
            be[i].meta.flags = 0u;
        }
    }

    qsort(be, count, sizeof(BuildEntry), cmp_build_entries);

    uint64_t cur_off = 16ull + (uint64_t)count * 32ull;
    for (uint32_t i = 0; i < count; i++) {
        be[i].meta.data_off = cur_off;
        cur_off += be[i].meta.stored_size;
    }

    FILE *fp = fopen(out_vpak_path, "wb");
    if (!fp) {
        for (uint32_t i = 0; i < count; i++) free(be[i].payload);
        free(be);
        return VSTR_ERR_IO;
    }

    uint8_t hdr[16];
    memset(hdr, 0, sizeof(hdr));
    wr_le32(hdr + 0, VSTR_VPAK_MAGIC);
    wr_le32(hdr + 4, 1u);
    wr_le32(hdr + 8, count);
    bool ok = (fwrite(hdr, 1, 16, fp) == 16);

    uint8_t rec[32];
    for (uint32_t i = 0; ok && i < count; i++) {
        wr_le64(rec + 0,  be[i].meta.hash);
        wr_le64(rec + 8,  be[i].meta.data_off);
        wr_le32(rec + 16, be[i].meta.raw_size);
        wr_le32(rec + 20, be[i].meta.stored_size);
        wr_le32(rec + 24, be[i].meta.crc32);
        wr_le32(rec + 28, be[i].meta.flags);
        ok = (fwrite(rec, 1, 32, fp) == 32);
    }
    for (uint32_t i = 0; ok && i < count; i++) {
        if (be[i].meta.stored_size > 0u) {
            ok = (fwrite(be[i].payload, 1, be[i].meta.stored_size, fp) == be[i].meta.stored_size);
        }
    }
    fclose(fp);
    for (uint32_t i = 0; i < count; i++) free(be[i].payload);
    free(be);
    return ok ? VSTR_OK : VSTR_ERR_IO;
}
