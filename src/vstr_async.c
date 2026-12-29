/* SPDX-License-Identifier: MIT */
#if defined(VITASTREAM_HOST_ONLY) || !defined(__vita__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <vitastream/vitastream.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

static uint64_t vstr_now_usec(void) { return sceKernelGetProcessTimeWide(); }
static void     vstr_sleep_us(uint32_t us) { sceKernelDelayThread(us); }

typedef SceKernelLwMutexWork VstrMtx;
static bool vstr_mtx_init(VstrMtx *m) { return sceKernelCreateLwMutex(m, "vstr_q", 0, 0, NULL) >= 0; }
static void vstr_mtx_destroy(VstrMtx *m) { sceKernelDeleteLwMutex(m); }
static void vstr_mtx_lock(VstrMtx *m) { sceKernelLockLwMutex(m, 1, NULL); }
static void vstr_mtx_unlock(VstrMtx *m) { sceKernelUnlockLwMutex(m, 1); }

#else
#include <pthread.h>
#include <time.h>

static uint64_t vstr_now_usec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}
static void vstr_sleep_us(uint32_t us) {
    struct timespec ts;
    ts.tv_sec = (time_t)(us / 1000000u);
    ts.tv_nsec = (long)(us % 1000000u) * 1000l;
    nanosleep(&ts, NULL);
}

typedef pthread_mutex_t VstrMtx;
static bool vstr_mtx_init(VstrMtx *m) { return pthread_mutex_init(m, NULL) == 0; }
static void vstr_mtx_destroy(VstrMtx *m) { pthread_mutex_destroy(m); }
static void vstr_mtx_lock(VstrMtx *m) { pthread_mutex_lock(m); }
static void vstr_mtx_unlock(VstrMtx *m) { pthread_mutex_unlock(m); }
#endif

struct VstrAsyncReq {
    char               path[384];
    VstrPriority       prio;
    VstrAsyncCallback  cb;
    void              *user;
    volatile int32_t   state;
    VstrResult         result;
    void              *data;
    size_t             size;
    struct VstrAsyncReq *next;
};

struct VstrAsync {
    VstrVfs       *vfs;
    VstrMtx        mtx;
    VstrAsyncReq  *head;
    volatile bool  stop;
    VstrAsyncStats stats;
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
    SceUID         tid;
    SceUID         wake_sema;
#else
    pthread_t      tid;
    pthread_cond_t wake_cond;
#endif
};

static void vstr_worker_body(VstrAsync *as) {
    for (;;) {
        vstr_mtx_lock(&as->mtx);
        while (!as->head && !as->stop) {
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
            vstr_mtx_unlock(&as->mtx);
            sceKernelWaitSema(as->wake_sema, 1, NULL);
            vstr_mtx_lock(&as->mtx);
#else
            pthread_cond_wait(&as->wake_cond, &as->mtx);
#endif
        }
        if (as->stop && !as->head) {
            vstr_mtx_unlock(&as->mtx);
            break;
        }
        VstrAsyncReq *req = as->head;
        if (req) {
            as->head = req->next;
            req->next = NULL;
            if (as->stats.queued_now > 0u) as->stats.queued_now--;
            if (req->state == VSTR_REQ_PENDING) {
                req->state = VSTR_REQ_RUNNING;
            }
        }
        vstr_mtx_unlock(&as->mtx);

        if (!req) continue;

        if (req->state == VSTR_REQ_CANCELED) {
            vstr_mtx_lock(&as->mtx);
            as->stats.requests_canceled++;
            vstr_mtx_unlock(&as->mtx);
            if (req->cb) req->cb(req, req->user);
            continue;
        }

        uint64_t t0 = vstr_now_usec();
        void *buf = NULL;
        size_t sz = 0u;
        VstrResult res = vstr_vfs_read_all(as->vfs, req->path, &buf, &sz);
        uint64_t dt = vstr_now_usec() - t0;

        req->data = buf;
        req->size = sz;
        req->result = res;
        req->state = (res == VSTR_OK) ? VSTR_REQ_DONE : VSTR_REQ_ERROR;

        vstr_mtx_lock(&as->mtx);
        if (res == VSTR_OK) {
            as->stats.requests_completed++;
            as->stats.bytes_delivered += (uint64_t)sz;
            as->stats.total_usec += dt;
        } else {
            as->stats.requests_failed++;
        }
        vstr_mtx_unlock(&as->mtx);

        if (req->cb) req->cb(req, req->user);
    }
}

#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
static int vstr_vita_trampoline(SceSize args, void *argp) {
    (void)args;
    VstrAsync *as = *(VstrAsync **)argp;
    vstr_worker_body(as);
    return 0;
}
#else
static void *vstr_host_trampoline(void *arg) {
    vstr_worker_body((VstrAsync *)arg);
    return NULL;
}
#endif

VstrAsync *vstr_async_create(VstrVfs *vfs, uint32_t worker_stack_bytes) {
    if (!vfs) return NULL;
    VstrAsync *as = (VstrAsync *)calloc(1, sizeof(VstrAsync));
    if (!as) return NULL;
    as->vfs = vfs;
    if (!vstr_mtx_init(&as->mtx)) {
        free(as);
        return NULL;
    }

#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
    as->wake_sema = sceKernelCreateSema("vstr_wake", 0, 0, 1024, NULL);
    if (as->wake_sema < 0) {
        vstr_mtx_destroy(&as->mtx);
        free(as);
        return NULL;
    }
    int stack = (int)(worker_stack_bytes ? worker_stack_bytes : 65536u);
    /* Pin background I/O to Core 2 (0x40000) to avoid contending with Core 0 game/render */
    as->tid = sceKernelCreateThread("vstr_async", vstr_vita_trampoline, 0x10000100, stack, 0, 0x40000, NULL);
    if (as->tid < 0) {
        sceKernelDeleteSema(as->wake_sema);
        vstr_mtx_destroy(&as->mtx);
        free(as);
        return NULL;
    }
    VstrAsync *self = as;
    if (sceKernelStartThread(as->tid, sizeof(self), &self) < 0) {
        sceKernelDeleteThread(as->tid);
        sceKernelDeleteSema(as->wake_sema);
        vstr_mtx_destroy(&as->mtx);
        free(as);
        return NULL;
    }
#else
    (void)worker_stack_bytes;
    pthread_cond_init(&as->wake_cond, NULL);
    if (pthread_create(&as->tid, NULL, vstr_host_trampoline, as) != 0) {
        pthread_cond_destroy(&as->wake_cond);
        vstr_mtx_destroy(&as->mtx);
        free(as);
        return NULL;
    }
#endif
    return as;
}

void vstr_async_destroy(VstrAsync *as) {
    if (!as) return;
    vstr_mtx_lock(&as->mtx);
    as->stop = true;
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
    vstr_mtx_unlock(&as->mtx);
    sceKernelSignalSema(as->wake_sema, 1);
    sceKernelWaitThreadEnd(as->tid, NULL, NULL);
    sceKernelDeleteThread(as->tid);
    sceKernelDeleteSema(as->wake_sema);
#else
    pthread_cond_signal(&as->wake_cond);
    vstr_mtx_unlock(&as->mtx);
    pthread_join(as->tid, NULL);
    pthread_cond_destroy(&as->wake_cond);
#endif
    vstr_mtx_destroy(&as->mtx);
    free(as);
}

VstrAsyncReq *vstr_async_read(VstrAsync *as, const char *virtual_path,
                              VstrPriority prio, VstrAsyncCallback cb, void *user) {
    if (!as || !virtual_path || !virtual_path[0]) return NULL;
    VstrAsyncReq *req = (VstrAsyncReq *)calloc(1, sizeof(VstrAsyncReq));
    if (!req) return NULL;
    snprintf(req->path, sizeof(req->path), "%s", virtual_path);
    req->prio = prio;
    req->cb = cb;
    req->user = user;
    req->state = VSTR_REQ_PENDING;
    req->result = VSTR_ERR_BUSY;

    /* Insert into priority-sorted linked list (higher prio first, FIFO within same prio) */
    vstr_mtx_lock(&as->mtx);
    VstrAsyncReq **pp = &as->head;
    while (*pp && (*pp)->prio >= prio) {
        pp = &(*pp)->next;
    }
    req->next = *pp;
    *pp = req;
    as->stats.queued_now++;
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
    vstr_mtx_unlock(&as->mtx);
    sceKernelSignalSema(as->wake_sema, 1);
#else
    pthread_cond_signal(&as->wake_cond);
    vstr_mtx_unlock(&as->mtx);
#endif
    return req;
}

VstrReqState vstr_req_state(const VstrAsyncReq *req) {
    if (!req) return VSTR_REQ_ERROR;
    return (VstrReqState)req->state;
}

VstrResult vstr_req_cancel(VstrAsyncReq *req) {
    if (!req) return VSTR_ERR_INVALID_ARG;
    if (req->state == VSTR_REQ_PENDING) {
        req->state = VSTR_REQ_CANCELED;
        req->result = VSTR_ERR_CANCELED;
        return VSTR_OK;
    }
    return VSTR_ERR_BUSY;
}

VstrResult vstr_req_wait(VstrAsyncReq *req) {
    if (!req) return VSTR_ERR_INVALID_ARG;
    while (req->state == VSTR_REQ_PENDING || req->state == VSTR_REQ_RUNNING) {
        vstr_sleep_us(500u);
    }
    return req->result;
}

void *vstr_req_take_data(VstrAsyncReq *req, size_t *out_size) {
    if (!req) return NULL;
    void *p = req->data;
    if (out_size) *out_size = req->size;
    req->data = NULL;
    req->size = 0u;
    return p;
}

void vstr_req_free(VstrAsyncReq *req) {
    if (!req) return;
    if (req->state == VSTR_REQ_PENDING || req->state == VSTR_REQ_RUNNING) {
        vstr_req_wait(req);
    }
    free(req->data);
    free(req);
}

void vstr_async_get_stats(const VstrAsync *as, VstrAsyncStats *out_stats) {
    if (!as || !out_stats) return;
    *out_stats = as->stats;
}
