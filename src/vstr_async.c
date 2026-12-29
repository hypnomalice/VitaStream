/* SPDX-License-Identifier: MIT */
#if defined(VITASTREAM_HOST_ONLY) || !defined(__vita__)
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
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
static uint64_t vstr_now_usec(void) { return sceKernelGetProcessTimeWide(); }
#else
#include <time.h>
static uint64_t vstr_now_usec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}
#endif

struct VstrAsyncReq {
    VstrAsync           *owner;
    char                 path[384];
    VstrPriority         prio;
    VstrAsyncCallback    cb;
    void                *user;
    int32_t              state;            /* Atomic VstrReqState */
    bool                 cancel_requested; /* Guarded by owner->mtx */
    bool                 worker_done;      /* Guarded by owner->mtx */
    VstrResult           result;
    void                *data;
    size_t               size;
    struct VstrAsyncReq *next;
};

struct VstrAsync {
    VstrVfs        *vfs;
    VstrMtx         mtx;
    VstrAsyncReq   *head;
    bool            stop;
    bool            worker_sleeping;
    VstrAsyncStats  stats;
    /* Growable worker-owned scratch buffer reused across compressed VPAK reads */
    uint8_t        *scratch_buf;
    size_t          scratch_cap;
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
    SceUID               tid;
    SceUID               wake_sema;
    SceKernelLwCondWork  done_cond;
#else
    pthread_t       tid;
    pthread_cond_t  wake_cond;
    pthread_cond_t  done_cond;
#endif
};

static void vstr_done_broadcast_locked(VstrAsync *as) {
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
    sceKernelSignalLwCondAll(&as->done_cond);
#else
    pthread_cond_broadcast(&as->done_cond);
#endif
}

static void vstr_worker_body(VstrAsync *as) {
    for (;;) {
        vstr_mtx_lock(&as->mtx);
        while (!as->head && !as->stop) {
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
            as->worker_sleeping = true;
            vstr_mtx_unlock(&as->mtx);
            sceKernelWaitSema(as->wake_sema, 1, NULL);
            vstr_mtx_lock(&as->mtx);
#else
            as->worker_sleeping = true;
            pthread_cond_wait(&as->wake_cond, &as->mtx);
            as->worker_sleeping = false;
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
            __atomic_store_n(&req->state, (int32_t)VSTR_REQ_RUNNING, __ATOMIC_RELEASE);
        }
        vstr_mtx_unlock(&as->mtx);

        if (!req) continue;

        uint64_t t0 = vstr_now_usec();
        void *buf = NULL;
        size_t sz = 0u;
        VstrResult res = vstr_vfs_read_all_scratch(as->vfs, req->path, &buf, &sz,
                                                   &as->scratch_buf, &as->scratch_cap);
        uint64_t dt = vstr_now_usec() - t0;

        vstr_mtx_lock(&as->mtx);
        bool canceled = req->cancel_requested;
        int32_t final_state;
        if (canceled) {
            free(buf);
            req->data   = NULL;
            req->size   = 0u;
            req->result = VSTR_ERR_CANCELED;
            final_state = (int32_t)VSTR_REQ_CANCELED;
            as->stats.requests_canceled++;
        } else {
            req->data   = buf;
            req->size   = sz;
            req->result = res;
            final_state = (res == VSTR_OK) ? (int32_t)VSTR_REQ_DONE : (int32_t)VSTR_REQ_ERROR;
            if (res == VSTR_OK) {
                as->stats.requests_completed++;
                as->stats.bytes_delivered += (uint64_t)sz;
                as->stats.total_usec += dt;
            } else {
                as->stats.requests_failed++;
            }
        }
        VstrAsyncCallback cb = req->cb;
        void *user = req->user;
        vstr_mtx_unlock(&as->mtx);

        /* Invoke user callback BEFORE publishing terminal state / signaling waiters
         * so vstr_req_wait() + vstr_req_free() can never UAF the request during callback. */
        if (cb) cb(req, user);

        vstr_mtx_lock(&as->mtx);
        req->worker_done = true;
        __atomic_store_n(&req->state, final_state, __ATOMIC_RELEASE);
        vstr_done_broadcast_locked(as);
        vstr_mtx_unlock(&as->mtx);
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
    if (!vstr_mtx_init(&as->mtx, "vstr_q")) {
        free(as);
        return NULL;
    }

#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
    as->wake_sema = sceKernelCreateSema("vstr_wake", 0, 0, 1, NULL);
    if (as->wake_sema < 0) {
        vstr_mtx_destroy(&as->mtx);
        free(as);
        return NULL;
    }
    if (sceKernelCreateLwCond(&as->done_cond, "vstr_done", 0, &as->mtx, NULL) < 0) {
        sceKernelDeleteSema(as->wake_sema);
        vstr_mtx_destroy(&as->mtx);
        free(as);
        return NULL;
    }
    int stack = (int)(worker_stack_bytes ? worker_stack_bytes : 65536u);
    /* Pin async LZ4 decompression worker to Core 1 to relieve Core 2 (audio/I/O) */
    as->tid = sceKernelCreateThread("vstr_async", vstr_vita_trampoline, 0x10000100, stack, 0,
                                    SCE_KERNEL_CPU_MASK_USER_1, NULL);
    if (as->tid < 0) {
        sceKernelDeleteLwCond(&as->done_cond);
        sceKernelDeleteSema(as->wake_sema);
        vstr_mtx_destroy(&as->mtx);
        free(as);
        return NULL;
    }
    VstrAsync *self = as;
    if (sceKernelStartThread(as->tid, sizeof(self), &self) < 0) {
        sceKernelDeleteThread(as->tid);
        sceKernelDeleteLwCond(&as->done_cond);
        sceKernelDeleteSema(as->wake_sema);
        vstr_mtx_destroy(&as->mtx);
        free(as);
        return NULL;
    }
#else
    (void)worker_stack_bytes;
    if (pthread_cond_init(&as->wake_cond, NULL) != 0) {
        vstr_mtx_destroy(&as->mtx);
        free(as);
        return NULL;
    }
    if (pthread_cond_init(&as->done_cond, NULL) != 0) {
        pthread_cond_destroy(&as->wake_cond);
        vstr_mtx_destroy(&as->mtx);
        free(as);
        return NULL;
    }
    if (pthread_create(&as->tid, NULL, vstr_host_trampoline, as) != 0) {
        pthread_cond_destroy(&as->done_cond);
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
    bool need_wake = as->worker_sleeping;
    if (need_wake) as->worker_sleeping = false;
    vstr_mtx_unlock(&as->mtx);
    if (need_wake) sceKernelSignalSema(as->wake_sema, 1);
    sceKernelWaitThreadEnd(as->tid, NULL, NULL);
    sceKernelDeleteThread(as->tid);
    sceKernelDeleteLwCond(&as->done_cond);
    sceKernelDeleteSema(as->wake_sema);
#else
    pthread_cond_signal(&as->wake_cond);
    vstr_mtx_unlock(&as->mtx);
    pthread_join(as->tid, NULL);
    pthread_cond_destroy(&as->done_cond);
    pthread_cond_destroy(&as->wake_cond);
#endif
    vstr_mtx_destroy(&as->mtx);
    free(as->scratch_buf);
    free(as);
}

VstrAsyncReq *vstr_async_read(VstrAsync *as, const char *virtual_path,
                              VstrPriority prio, VstrAsyncCallback cb, void *user) {
    if (!as || !virtual_path || !virtual_path[0]) return NULL;
    VstrAsyncReq *req = (VstrAsyncReq *)calloc(1, sizeof(VstrAsyncReq));
    if (!req) return NULL;
    req->owner = as;
    snprintf(req->path, sizeof(req->path), "%s", virtual_path);
    req->prio   = prio;
    req->cb     = cb;
    req->user   = user;
    req->result = VSTR_ERR_BUSY;
    __atomic_store_n(&req->state, (int32_t)VSTR_REQ_PENDING, __ATOMIC_RELAXED);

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
    bool need_wake = as->worker_sleeping;
    if (need_wake) as->worker_sleeping = false;
    vstr_mtx_unlock(&as->mtx);
    if (need_wake) sceKernelSignalSema(as->wake_sema, 1);
#else
    pthread_cond_signal(&as->wake_cond);
    vstr_mtx_unlock(&as->mtx);
#endif
    return req;
}

VstrReqState vstr_req_state(const VstrAsyncReq *req) {
    if (!req) return VSTR_REQ_ERROR;
    return (VstrReqState)__atomic_load_n(&req->state, __ATOMIC_ACQUIRE);
}

VstrResult vstr_req_cancel(VstrAsyncReq *req) {
    if (!req) return VSTR_ERR_INVALID_ARG;
    VstrReqState st = (VstrReqState)__atomic_load_n(&req->state, __ATOMIC_ACQUIRE);
    if (st != VSTR_REQ_PENDING && st != VSTR_REQ_RUNNING) {
        return VSTR_ERR_BUSY;
    }
    VstrAsync *as = req->owner;
    if (!as) return VSTR_ERR_BUSY;

    vstr_mtx_lock(&as->mtx);
    st = (VstrReqState)__atomic_load_n(&req->state, __ATOMIC_RELAXED);
    if (st == VSTR_REQ_PENDING) {
        VstrAsyncReq **pp = &as->head;
        while (*pp) {
            if (*pp == req) {
                *pp = req->next;
                req->next = NULL;
                if (as->stats.queued_now > 0u) as->stats.queued_now--;
                break;
            }
            pp = &(*pp)->next;
        }
        as->stats.requests_canceled++;
        req->result      = VSTR_ERR_CANCELED;
        req->worker_done = true;
        __atomic_store_n(&req->state, (int32_t)VSTR_REQ_CANCELED, __ATOMIC_RELEASE);
        vstr_done_broadcast_locked(as);
        vstr_mtx_unlock(&as->mtx);
        return VSTR_OK;
    }
    if (st == VSTR_REQ_RUNNING) {
        req->cancel_requested = true;
    }
    vstr_mtx_unlock(&as->mtx);
    return VSTR_ERR_BUSY;
}

VstrResult vstr_req_wait(VstrAsyncReq *req) {
    if (!req) return VSTR_ERR_INVALID_ARG;
    VstrReqState st = (VstrReqState)__atomic_load_n(&req->state, __ATOMIC_ACQUIRE);
    if (st != VSTR_REQ_PENDING && st != VSTR_REQ_RUNNING) {
        return req->result;
    }
    VstrAsync *as = req->owner;
    if (!as) return req->result;

    vstr_mtx_lock(&as->mtx);
    while (!req->worker_done) {
#if defined(__vita__) && !defined(VITASTREAM_HOST_ONLY)
        sceKernelWaitLwCond(&as->done_cond, NULL);
#else
        pthread_cond_wait(&as->done_cond, &as->mtx);
#endif
    }
    VstrResult res = req->result;
    vstr_mtx_unlock(&as->mtx);
    return res;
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
    VstrReqState st = (VstrReqState)__atomic_load_n(&req->state, __ATOMIC_ACQUIRE);
    if (st == VSTR_REQ_PENDING || st == VSTR_REQ_RUNNING) {
        vstr_req_wait(req);
    }
    free(req->data);
    free(req);
}

void vstr_async_get_stats(const VstrAsync *as, VstrAsyncStats *out_stats) {
    if (!as || !out_stats) return;
    VstrAsync *mut = (VstrAsync *)as;
    vstr_mtx_lock(&mut->mtx);
    *out_stats = as->stats;
    vstr_mtx_unlock(&mut->mtx);
}
