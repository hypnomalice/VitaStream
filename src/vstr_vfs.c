/* SPDX-License-Identifier: MIT */
#if !defined(_WIN32) && !defined(__vita__)
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <vitastream/vitastream.h>
#include "vstr_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#else
#include <sys/stat.h>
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
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
    SceUID         vpak_fd;
#else
    FILE          *vpak_fp;
#endif
    VpakDiskEntry *entries;
    uint32_t       entry_count;
} VfsMount;

struct VstrVfs {
    VfsMount *mounts;
    uint32_t  mount_count;
    uint32_t  mount_cap;
    VstrMtx   io_mtx;
    volatile int verify_crc;
};

void vstr_vfs_set_verify_crc(VstrVfs *vfs, bool enable) {
    if (!vfs) return;
    __atomic_store_n(&vfs->verify_crc, enable ? 1 : 0, __ATOMIC_RELEASE);
}

bool vstr_vfs_get_verify_crc(const VstrVfs *vfs) {
    if (!vfs) return false;
    return __atomic_load_n(&vfs->verify_crc, __ATOMIC_ACQUIRE) != 0;
}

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

#if !(defined(__vita__) && !defined(VITASTREAM_HOST_ONLY))
static bool vfs_fseek64(FILE *fp, uint64_t off, int whence) {
#if defined(_WIN32)
    return _fseeki64(fp, (__int64)off, whence) == 0;
#else
    return fseeko(fp, (off_t)off, whence) == 0;
#endif
}

static int64_t vfs_ftell64(FILE *fp) {
#if defined(_WIN32)
    return (int64_t)_ftelli64(fp);
#else
    return (int64_t)ftello(fp);
#endif
}
#else
static bool vfs_vita_pread_all(SceUID fd, void *dst, size_t len, uint64_t off) {
    uint8_t *out = (uint8_t *)dst;
    size_t done = 0u;
    while (done < len) {
        int n = sceIoPread(fd, out + done, (SceSize)(len - done), (SceOff)(off + done));
        if (n <= 0) return false;
        done += (size_t)n;
    }
    return true;
}
#endif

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
    if (!vfs) return NULL;
    if (!vstr_mtx_init(&vfs->io_mtx, "vstr_vfs")) {
        free(vfs);
        return NULL;
    }
    return vfs;
}

void vstr_vfs_destroy(VstrVfs *vfs) {
    if (!vfs) return;
    for (uint32_t i = 0; i < vfs->mount_count; i++) {
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
        if (vfs->mounts[i].kind == MOUNT_VPAK && vfs->mounts[i].vpak_fd >= 0) {
            sceIoClose(vfs->mounts[i].vpak_fd);
        }
#else
        if (vfs->mounts[i].vpak_fp) fclose(vfs->mounts[i].vpak_fp);
#endif
        free(vfs->mounts[i].entries);
    }
    free(vfs->mounts);
    vstr_mtx_destroy(&vfs->io_mtx);
    free(vfs);
}

static VstrResult vfs_add_mount(VstrVfs *vfs, const VfsMount *m) {
    vstr_mtx_lock(&vfs->io_mtx);
    if (vfs->mount_count >= vfs->mount_cap) {
        uint32_t ncap = vfs->mount_cap ? vfs->mount_cap * 2u : 8u;
        VfsMount *nm = (VfsMount *)realloc(vfs->mounts, (size_t)ncap * sizeof(VfsMount));
        if (!nm) {
            vstr_mtx_unlock(&vfs->io_mtx);
            return VSTR_ERR_NO_MEM;
        }
        vfs->mounts = nm;
        vfs->mount_cap = ncap;
    }
    vfs->mounts[vfs->mount_count++] = *m;
    qsort(vfs->mounts, vfs->mount_count, sizeof(VfsMount), cmp_mounts_desc);
    vstr_mtx_unlock(&vfs->io_mtx);
    return VSTR_OK;
}

VstrResult vstr_vfs_mount_dir(VstrVfs *vfs, const char *dir_path, int32_t priority) {
    if (!vfs || !dir_path || !dir_path[0]) return VSTR_ERR_INVALID_ARG;
    VfsMount m;
    memset(&m, 0, sizeof(m));
    m.kind = MOUNT_DIR;
    m.priority = priority;
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
    m.vpak_fd = -1;
#endif
    snprintf(m.path, sizeof(m.path), "%s", dir_path);
    size_t len = strlen(m.path);
    while (len > 1 && (m.path[len - 1] == '/' || m.path[len - 1] == '\\')) {
        m.path[--len] = '\0';
    }
    return vfs_add_mount(vfs, &m);
}

VstrResult vstr_vfs_mount_vpak(VstrVfs *vfs, const char *vpak_path, int32_t priority) {
    if (!vfs || !vpak_path || !vpak_path[0]) return VSTR_ERR_INVALID_ARG;

    uint8_t hdr[16];
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
    SceUID fd = sceIoOpen(vpak_path, SCE_O_RDONLY, 0);
    if (fd < 0) return VSTR_ERR_IO;
    if (!vfs_vita_pread_all(fd, hdr, sizeof(hdr), 0ull)) {
        sceIoClose(fd);
        return VSTR_ERR_BAD_FORMAT;
    }
#else
    FILE *fp = fopen(vpak_path, "rb");
    if (!fp) return VSTR_ERR_IO;
    /* Set buffer BEFORE any I/O to avoid C11 UB. */
    setvbuf(fp, NULL, _IOFBF, 32768);
    if (fread(hdr, 1, 16, fp) != 16) {
        fclose(fp);
        return VSTR_ERR_BAD_FORMAT;
    }
#endif

    uint32_t magic   = rd_le32(hdr + 0);
    uint32_t version = rd_le32(hdr + 4);
    uint32_t count   = rd_le32(hdr + 8);
    if (magic != VSTR_VPAK_MAGIC || version != 1u || count > 262144u) {
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
        sceIoClose(fd);
#else
        fclose(fp);
#endif
        return VSTR_ERR_BAD_FORMAT;
    }

    VpakDiskEntry *ents = (VpakDiskEntry *)calloc(count ? count : 1u, sizeof(VpakDiskEntry));
    if (!ents) {
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
        sceIoClose(fd);
#else
        fclose(fp);
#endif
        return VSTR_ERR_NO_MEM;
    }

    if (count > 0u) {
        size_t toc_bytes = (size_t)count * 32u;
        uint8_t *raw_toc = (uint8_t *)malloc(toc_bytes);
        if (!raw_toc) {
            free(ents);
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
            sceIoClose(fd);
#else
            fclose(fp);
#endif
            return VSTR_ERR_NO_MEM;
        }
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
        bool toc_ok = vfs_vita_pread_all(fd, raw_toc, toc_bytes, 16ull);
#else
        bool toc_ok = (fread(raw_toc, 1, toc_bytes, fp) == toc_bytes);
#endif
        if (!toc_ok) {
            free(raw_toc);
            free(ents);
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
            sceIoClose(fd);
#else
            fclose(fp);
#endif
            return VSTR_ERR_BAD_FORMAT;
        }
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t *rec = raw_toc + (size_t)i * 32u;
            ents[i].hash        = rd_le64(rec + 0);
            ents[i].data_off    = rd_le64(rec + 8);
            ents[i].raw_size    = rd_le32(rec + 16);
            ents[i].stored_size = rd_le32(rec + 20);
            ents[i].crc32       = rd_le32(rec + 24);
            ents[i].flags       = rd_le32(rec + 28);
        }
        free(raw_toc);
    }

    qsort(ents, count, sizeof(VpakDiskEntry), cmp_entries_hash);

    VfsMount m;
    memset(&m, 0, sizeof(m));
    m.kind = MOUNT_VPAK;
    m.priority = priority;
    snprintf(m.path, sizeof(m.path), "%s", vpak_path);
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
    m.vpak_fd = fd;
#else
    m.vpak_fp = fp;
#endif
    m.entries = ents;
    m.entry_count = count;
    VstrResult res = vfs_add_mount(vfs, &m);
    if (res != VSTR_OK) {
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
        sceIoClose(fd);
#else
        fclose(fp);
#endif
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
    VstrVfs *mut_vfs = (VstrVfs *)vfs;

    vstr_mtx_lock(&mut_vfs->io_mtx);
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
                vstr_mtx_unlock(&mut_vfs->io_mtx);
                return VSTR_OK;
            }
        } else {
            char full[640];
            build_dir_full_path(m->path, virtual_path, full, sizeof(full));
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
            SceIoStat st;
            memset(&st, 0, sizeof(st));
            if (sceIoGetstat(full, &st) == 0 && !SCE_S_ISDIR(st.st_mode) && st.st_size >= 0) {
                if (out_stat) {
                    uint32_t sz = (st.st_size > (SceOff)UINT32_MAX) ? UINT32_MAX : (uint32_t)st.st_size;
                    out_stat->size           = sz;
                    out_stat->stored_size    = sz;
                    out_stat->crc32          = 0u;
                    out_stat->compressed_lz4 = false;
                    out_stat->mount_priority = m->priority;
                }
                vstr_mtx_unlock(&mut_vfs->io_mtx);
                return VSTR_OK;
            }
#else
            struct stat st;
            if (stat(full, &st) == 0 && !S_ISDIR(st.st_mode) && st.st_size >= 0) {
                if (out_stat) {
                    uint32_t sz = ((uint64_t)st.st_size > (uint64_t)UINT32_MAX)
                                ? UINT32_MAX : (uint32_t)st.st_size;
                    out_stat->size           = sz;
                    out_stat->stored_size    = sz;
                    out_stat->crc32          = 0u;
                    out_stat->compressed_lz4 = false;
                    out_stat->mount_priority = m->priority;
                }
                vstr_mtx_unlock(&mut_vfs->io_mtx);
                return VSTR_OK;
            }
#endif
        }
    }
    vstr_mtx_unlock(&mut_vfs->io_mtx);
    return VSTR_ERR_NOT_FOUND;
}

bool vstr_vfs_exists(const VstrVfs *vfs, const char *virtual_path) {
    return vstr_vfs_stat(vfs, virtual_path, NULL) == VSTR_OK;
}

VstrResult vstr_vfs_read_all_scratch(const VstrVfs *vfs, const char *virtual_path,
                                     void **out_data, size_t *out_size,
                                     uint8_t **scratch_buf, size_t *scratch_cap) {
    if (!vfs || !virtual_path || !out_data || !out_size) return VSTR_ERR_INVALID_ARG;
    *out_data = NULL;
    *out_size = 0u;

    uint64_t h = vstr_hash_path(virtual_path);
    VstrVfs *mut_vfs = (VstrVfs *)vfs;
    bool check_crc = (__atomic_load_n(&vfs->verify_crc, __ATOMIC_ACQUIRE) != 0);

    vstr_mtx_lock(&mut_vfs->io_mtx);
    for (uint32_t i = 0; i < vfs->mount_count; i++) {
        const VfsMount *m = &vfs->mounts[i];
        if (m->kind == MOUNT_VPAK) {
            const VpakDiskEntry *e = vpak_find(m, h);
            if (!e) continue;

            VpakDiskEntry meta = *e;
            bool is_lz4 = ((meta.flags & VSTR_VPAK_FLAG_LZ4) != 0u);
            size_t need_stored = meta.stored_size ? meta.stored_size : 1u;

            /* Copy VPAK entry metadata + fd under io_mtx, then run sceIoPread lock-free on Vita */
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
            SceUID vpak_fd = m->vpak_fd;
            vstr_mtx_unlock(&mut_vfs->io_mtx);

            uint8_t *stored = NULL;
            bool used_scratch = false;
            if (is_lz4 && scratch_buf && scratch_cap) {
                if (*scratch_cap < need_stored) {
                    uint8_t *nb = (uint8_t *)realloc(*scratch_buf, need_stored);
                    if (!nb) return VSTR_ERR_NO_MEM;
                    *scratch_buf = nb;
                    *scratch_cap = need_stored;
                }
                stored = *scratch_buf;
                used_scratch = true;
            } else {
                stored = (uint8_t *)malloc(need_stored);
                if (!stored) return VSTR_ERR_NO_MEM;
            }

            bool io_ok = (vpak_fd >= 0) &&
                         (meta.stored_size == 0u ||
                          vfs_vita_pread_all(vpak_fd, stored, meta.stored_size, meta.data_off));
#else
            uint8_t *stored = NULL;
            bool used_scratch = false;
            if (is_lz4 && scratch_buf && scratch_cap) {
                if (*scratch_cap < need_stored) {
                    uint8_t *nb = (uint8_t *)realloc(*scratch_buf, need_stored);
                    if (!nb) {
                        vstr_mtx_unlock(&mut_vfs->io_mtx);
                        return VSTR_ERR_NO_MEM;
                    }
                    *scratch_buf = nb;
                    *scratch_cap = need_stored;
                }
                stored = *scratch_buf;
                used_scratch = true;
            } else {
                stored = (uint8_t *)malloc(need_stored);
                if (!stored) {
                    vstr_mtx_unlock(&mut_vfs->io_mtx);
                    return VSTR_ERR_NO_MEM;
                }
            }

            bool io_ok = false;
            FILE *fp = m->vpak_fp;
            bool opened_temp = false;
            if (!fp) {
                fp = fopen(m->path, "rb");
                opened_temp = (fp != NULL);
            }
            if (fp && vfs_fseek64(fp, meta.data_off, SEEK_SET)) {
                io_ok = (meta.stored_size == 0u ||
                         fread(stored, 1, meta.stored_size, fp) == meta.stored_size);
            }
            if (opened_temp) fclose(fp);
            vstr_mtx_unlock(&mut_vfs->io_mtx);
#endif

            if (!io_ok) {
                if (!used_scratch) free(stored);
                return VSTR_ERR_IO;
            }

            uint8_t *final_buf = stored;
            if (is_lz4) {
                final_buf = (uint8_t *)malloc(meta.raw_size ? meta.raw_size : 1u);
                if (!final_buf) {
                    if (!used_scratch) free(stored);
                    return VSTR_ERR_NO_MEM;
                }
                size_t dec = vstr_lz4_decompress(stored, meta.stored_size, final_buf, meta.raw_size);
                if (!used_scratch) free(stored);
                if (dec != meta.raw_size) {
                    free(final_buf);
                    return VSTR_ERR_CORRUPT;
                }
            }

            if (check_crc && vstr_crc32(final_buf, meta.raw_size) != meta.crc32) {
                free(final_buf);
                return VSTR_ERR_CORRUPT;
            }

            *out_data = final_buf;
            *out_size = meta.raw_size;
            return VSTR_OK;
        } else {
            char full[640];
            build_dir_full_path(m->path, virtual_path, full, sizeof(full));
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
            SceUID fd = sceIoOpen(full, SCE_O_RDONLY, 0);
            if (fd < 0) continue;
            vstr_mtx_unlock(&mut_vfs->io_mtx);

            SceIoStat st;
            memset(&st, 0, sizeof(st));
            if (sceIoGetstatByFd(fd, &st) < 0 || st.st_size < 0 ||
                (uint64_t)st.st_size >= (uint64_t)SIZE_MAX) {
                sceIoClose(fd);
                return VSTR_ERR_IO;
            }
            size_t sz = (size_t)st.st_size;
            uint8_t *buf = (uint8_t *)malloc(sz + 1u);
            if (!buf) {
                sceIoClose(fd);
                return VSTR_ERR_NO_MEM;
            }
            bool ok = (sz == 0u || vfs_vita_pread_all(fd, buf, sz, 0ull));
            sceIoClose(fd);
            if (!ok) {
                free(buf);
                return VSTR_ERR_IO;
            }
            buf[sz] = 0;
            *out_data = buf;
            *out_size = sz;
            return VSTR_OK;
#else
            FILE *fp = fopen(full, "rb");
            if (!fp) continue;
            vstr_mtx_unlock(&mut_vfs->io_mtx);

            if (!vfs_fseek64(fp, 0u, SEEK_END)) {
                fclose(fp);
                return VSTR_ERR_IO;
            }
            int64_t sz = vfs_ftell64(fp);
            if (sz < 0 || (uint64_t)sz >= (uint64_t)SIZE_MAX) {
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
#endif
        }
    }
    vstr_mtx_unlock(&mut_vfs->io_mtx);
    return VSTR_ERR_NOT_FOUND;
}

VstrResult vstr_vfs_read_all(const VstrVfs *vfs, const char *virtual_path,
                             void **out_data, size_t *out_size) {
    return vstr_vfs_read_all_scratch(vfs, virtual_path, out_data, out_size, NULL, NULL);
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
    for (uint32_t i = 0; i < count; i++) {
        if (!items[i].virtual_path || !items[i].virtual_path[0]) return VSTR_ERR_INVALID_ARG;
        if (items[i].data == NULL && items[i].size > 0u) return VSTR_ERR_INVALID_ARG;
#if SIZE_MAX > UINT32_MAX
        if (items[i].size > (size_t)UINT32_MAX) return VSTR_ERR_INVALID_ARG;
#endif
    }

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
