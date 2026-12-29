/* SPDX-License-Identifier: MIT */
#ifndef VSTR_INTERNAL_H
#define VSTR_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <vitastream/vitastream.h>

#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
#include <psp2/kernel/threadmgr.h>
typedef SceKernelLwMutexWork VstrMtx;
static inline bool vstr_mtx_init(VstrMtx *m, const char *name) {
    return sceKernelCreateLwMutex(m, name, 0, 0, NULL) >= 0;
}
static inline void vstr_mtx_destroy(VstrMtx *m) { sceKernelDeleteLwMutex(m); }
static inline void vstr_mtx_lock(VstrMtx *m)    { sceKernelLockLwMutex(m, 1, NULL); }
static inline void vstr_mtx_unlock(VstrMtx *m)  { sceKernelUnlockLwMutex(m, 1); }
#else
#include <pthread.h>
typedef pthread_mutex_t VstrMtx;
static inline bool vstr_mtx_init(VstrMtx *m, const char *name) {
    (void)name;
    return pthread_mutex_init(m, NULL) == 0;
}
static inline void vstr_mtx_destroy(VstrMtx *m) { pthread_mutex_destroy(m); }
static inline void vstr_mtx_lock(VstrMtx *m)    { pthread_mutex_lock(m); }
static inline void vstr_mtx_unlock(VstrMtx *m)  { pthread_mutex_unlock(m); }
#endif

VstrResult vstr_vfs_read_all_scratch(const VstrVfs *vfs, const char *virtual_path,
                                     void **out_data, size_t *out_size,
                                     uint8_t **scratch_buf, size_t *scratch_cap);

#endif /* VSTR_INTERNAL_H */
