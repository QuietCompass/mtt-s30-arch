/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <glvnd/libeglabi.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "mtgpu_guard_common.h"
#include "kwin_idle_fence.h"

#ifndef GUARD_TARGET_PATH
#define GUARD_TARGET_PATH "/usr/lib/libEGL_mtgpu.so.0"
#endif

#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#define EGL_SYNC_NATIVE_FENCE_FD_ANDROID 0x3145
#define EGL_NO_NATIVE_FENCE_FD_ANDROID (-1)
#endif

#ifndef EGL_LINUX_DMA_BUF_EXT
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#define EGL_DMA_BUF_PLANE0_FD_EXT 0x3272
#endif

/*
 * On MTT S30 (sync_mode >= 2 / MTSem semaphore mode), libGLESv2_MUSA_MESA.so
 * cannot export a PVR native sync_file fd, so vendor eglDupNativeFenceFDANDROID
 * always returns -1 (causing Chromium/Electron SIGTRAP). Stripping
 * EGL_ANDROID_native_fence_sync avoids the crash, but also causes Chromium
 * Ozone/Wayland to skip end-of-frame glFlush(), leaving PowerVR TBDR renders
 * unkicked in the bound DMA-BUF FBO (invisible popups / flickering).
 *
 * Implement EGL_SYNC_NATIVE_FENCE_ANDROID cleanly in the GLVND guard using:
 *   1. Refcounted dup'd dma_buf fds tracked from EGL_LINUX_DMA_BUF_EXT images
 *      through GL share-group textures/renderbuffers and per-context FBOs.
 *   2. End-of-frame async glFlush() + DMA_BUF_IOCTL_EXPORT_SYNC_FILE to obtain
 *      a real kernel sync_file fd with zero CPU/GPU stall (1 flush per frame).
 *   3. Direct GL_DRAW_FRAMEBUFFER_BINDING / attachment query fallback so
 *      callers linked directly to libGLESv2 (e.g. libepoxy / KWin) also hit
 *      the async DMA-BUF path.
 *   4. If no target fence can be exported, complete the context with
 *      glFinish. KWin can export an already-signalled file from an idle
 *      page without creating and tearing down a second GBM device.
 *      Keep the old GBM fallback when udmabuf is unavailable.
 */

struct s30_dmabuf_ref {
    _Atomic int ref;
    int fd;
};

static struct s30_dmabuf_ref *dmabuf_ref_new(int src_fd)
{
    int dup_fd;
    struct s30_dmabuf_ref *r;

    if (src_fd < 0)
        return NULL;
    dup_fd = fcntl(src_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0)
        return NULL;
    r = calloc(1, sizeof(*r));
    if (!r) {
        close(dup_fd);
        return NULL;
    }
    atomic_init(&r->ref, 1);
    r->fd = dup_fd;
    return r;
}

static struct s30_dmabuf_ref *dmabuf_ref_get(struct s30_dmabuf_ref *r)
{
    if (r)
        atomic_fetch_add_explicit(&r->ref, 1, memory_order_relaxed);
    return r;
}

static void dmabuf_ref_put(struct s30_dmabuf_ref *r)
{
    if (!r)
        return;
    if (atomic_fetch_sub_explicit(&r->ref, 1, memory_order_acq_rel) == 1) {
        if (r->fd >= 0)
            close(r->fd);
        free(r);
    }
}

#define MAX_DMABUF_IMAGES 2048
#define MAX_CTXS 128
#define MAX_TEX_SLOTS 1024
#define MAX_RBO_SLOTS 256
#define MAX_FBO_SLOTS 256
#define MAX_SYNCS 1024

struct s30_img_entry {
    EGLImage image;
    struct s30_dmabuf_ref *ref;
};

struct s30_obj_slot {
    GLuint id;
    struct s30_dmabuf_ref *ref;
};

struct s30_share_group {
    int ref;
    unsigned int tex_evict;
    unsigned int rbo_evict;
    struct s30_obj_slot texs[MAX_TEX_SLOTS];
    struct s30_obj_slot rbos[MAX_RBO_SLOTS];
};

struct s30_ctx_state {
    EGLContext ctx;
    struct s30_share_group *sg;
    GLuint draw_fbo;
    unsigned int fbo_evict;
    struct s30_obj_slot fbos[MAX_FBO_SLOTS];
    struct s30_dmabuf_ref *last_drawn;
};

struct s30_native_sync {
    int sync_fd;
    int in_use;
};

static pthread_mutex_t g_egl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;

static void *g_target_handle = NULL;
static __PFNEGLMAINPROC g_real_egl_main = NULL;
static void *(*g_real_get_proc)(const char *procName) = NULL;

static struct s30_img_entry g_images[MAX_DMABUF_IMAGES];
static unsigned int g_img_evict_cursor = 0;
static struct s30_ctx_state g_ctxs[MAX_CTXS];
static struct s30_native_sync g_syncs[MAX_SYNCS];
static int g_dummy_dmabuf_fd = -1;
static int g_dummy_attempted = 0;

static _Thread_local EGLContext tls_ctx = EGL_NO_CONTEXT;
static _Thread_local int tls_in_hook = 0;

/* Optional debug logging via MTT_S30_FENCE_DEBUG=1 */
static int g_debug = -1;
static int debug_enabled(void)
{
    if (g_debug < 0) {
        const char *v = getenv("MTT_S30_FENCE_DEBUG");
        g_debug = (v && v[0] == '1') ? 1 : 0;
    }
    return g_debug;
}

static _Atomic unsigned long g_cnt_img = 0;
static _Atomic unsigned long g_cnt_sync_dmabuf = 0;
static _Atomic unsigned long g_cnt_sync_query = 0;
static _Atomic unsigned long g_cnt_kwin_idle = 0;
static _Atomic unsigned long g_cnt_sync_fallback = 0;
static _Atomic unsigned long g_cnt_sync_in = 0;
static _Atomic unsigned long g_cnt_dup = 0;
static _Atomic unsigned long g_cnt_flush = 0;
static _Atomic unsigned long g_cnt_wait = 0;
static _Atomic unsigned long g_cnt_destroy_wait = 0;

static void log_stat(const char *tag, _Atomic unsigned long *c)
{
    unsigned long n;
    int saved_errno;
    if (!debug_enabled())
        return;
    saved_errno = errno;
    n = atomic_fetch_add(c, 1) + 1;
    if (n <= 5 || (n % 120) == 0)
        fprintf(stderr, "S30FENCE %d %s %lu\n", getpid(), tag, n);
    errno = saved_errno;
}

static int get_dummy_dmabuf_fd_locked(void)
{
    if (g_dummy_dmabuf_fd >= 0 || g_dummy_attempted)
        return g_dummy_dmabuf_fd;
    g_dummy_attempted = 1;

    int drm_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (drm_fd < 0)
        return -1;
    void *libgbm = dlopen("libgbm.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!libgbm) {
        close(drm_fd);
        return -1;
    }
    void *(*fn_create_dev)(int) = dlsym(libgbm, "gbm_create_device");
    void *(*fn_bo_create)(void *, uint32_t, uint32_t, uint32_t, uint32_t) =
        dlsym(libgbm, "gbm_bo_create");
    int (*fn_bo_get_fd)(void *) = dlsym(libgbm, "gbm_bo_get_fd");
    void (*fn_bo_destroy)(void *) = dlsym(libgbm, "gbm_bo_destroy");
    void (*fn_dev_destroy)(void *) = dlsym(libgbm, "gbm_device_destroy");
    if (fn_create_dev && fn_bo_create && fn_bo_get_fd && fn_bo_destroy && fn_dev_destroy) {
        void *gdev = fn_create_dev(drm_fd);
        if (gdev) {
            /* GBM_FORMAT_ARGB8888 = 0x34325241, GBM_BO_USE_RENDERING = 4 */
            void *bo = fn_bo_create(gdev, 16, 16, 0x34325241u, 4u);
            if (bo) {
                int fd = fn_bo_get_fd(bo);
                if (fd >= 0) {
                    fcntl(fd, F_SETFD, FD_CLOEXEC);
                    g_dummy_dmabuf_fd = fd;
                }
                fn_bo_destroy(bo);
            }
            fn_dev_destroy(gdev);
        }
    }
    close(drm_fd);
    return g_dummy_dmabuf_fd;
}

static int export_sync_file_from_dmabuf_flags(int dmabuf_fd, uint32_t flags)
{
    struct dma_buf_export_sync_file esf;
    if (dmabuf_fd < 0)
        return -1;
    memset(&esf, 0, sizeof(esf));
    esf.flags = flags;
    esf.fd = -1;
    if (ioctl(dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &esf) == 0 && esf.fd >= 0) {
        fcntl(esf.fd, F_SETFD, FD_CLOEXEC);
        return esf.fd;
    }
    return -1;
}

static int export_sync_file_from_dmabuf(int dmabuf_fd)
{
    return export_sync_file_from_dmabuf_flags(dmabuf_fd, DMA_BUF_SYNC_READ);
}

static void wait_dmabuf_idle_before_destroy(int dmabuf_fd)
{
    int saved_errno = errno;
    int sfd = export_sync_file_from_dmabuf_flags(dmabuf_fd, DMA_BUF_SYNC_RW);
    if (sfd < 0) {
        errno = saved_errno;
        return;
    }
    struct pollfd pfd = { .fd = sfd, .events = POLLIN };
    if (poll(&pfd, 1, 0) == 0) {
        int r;
        do {
            r = poll(&pfd, 1, 200);
        } while (r < 0 && errno == EINTR);
        log_stat("destroy_wait", &g_cnt_destroy_wait);
    }
    close(sfd);
    errno = saved_errno;
}

/* ---- Real function pointer types ---- */
typedef EGLContext (EGLAPIENTRY *PFN_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
typedef EGLContext (EGLAPIENTRY *PFN_eglGetCurrentContext)(void);
typedef EGLBoolean (EGLAPIENTRY *PFN_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef EGLBoolean (EGLAPIENTRY *PFN_eglDestroyContext)(EGLDisplay, EGLContext);
typedef EGLImageKHR (EGLAPIENTRY *PFN_eglCreateImageKHR)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
typedef EGLImage (EGLAPIENTRY *PFN_eglCreateImage)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLAttrib *);
typedef EGLBoolean (EGLAPIENTRY *PFN_eglDestroyImageKHR)(EGLDisplay, EGLImageKHR);
typedef EGLBoolean (EGLAPIENTRY *PFN_eglDestroyImage)(EGLDisplay, EGLImage);
typedef EGLSyncKHR (EGLAPIENTRY *PFN_eglCreateSyncKHR)(EGLDisplay, EGLenum, const EGLint *);
typedef EGLSync (EGLAPIENTRY *PFN_eglCreateSync)(EGLDisplay, EGLenum, const EGLAttrib *);
typedef EGLBoolean (EGLAPIENTRY *PFN_eglDestroySyncKHR)(EGLDisplay, EGLSyncKHR);
typedef EGLBoolean (EGLAPIENTRY *PFN_eglDestroySync)(EGLDisplay, EGLSync);
typedef EGLint (EGLAPIENTRY *PFN_eglClientWaitSyncKHR)(EGLDisplay, EGLSyncKHR, EGLint, EGLTimeKHR);
typedef EGLint (EGLAPIENTRY *PFN_eglClientWaitSync)(EGLDisplay, EGLSync, EGLint, EGLTime);
typedef EGLint (EGLAPIENTRY *PFN_eglWaitSyncKHR)(EGLDisplay, EGLSyncKHR, EGLint);
typedef EGLBoolean (EGLAPIENTRY *PFN_eglWaitSync)(EGLDisplay, EGLSync, EGLint);
typedef EGLBoolean (EGLAPIENTRY *PFN_eglGetSyncAttribKHR)(EGLDisplay, EGLSyncKHR, EGLint, EGLint *);
typedef EGLBoolean (EGLAPIENTRY *PFN_eglGetSyncAttrib)(EGLDisplay, EGLSync, EGLint, EGLAttrib *);
typedef EGLint (EGLAPIENTRY *PFN_eglDupNativeFenceFDANDROID)(EGLDisplay, EGLSyncKHR);

typedef void (GL_APIENTRY *PFN_glGetIntegerv)(GLenum, GLint *);
typedef void (GL_APIENTRY *PFN_glGetFramebufferAttachmentParameteriv)(GLenum, GLenum, GLenum, GLint *);
typedef void (GL_APIENTRY *PFN_glFlush)(void);
typedef void (GL_APIENTRY *PFN_glFinish)(void);
typedef void (GL_APIENTRY *PFN_glEGLImageTargetTexture2DOES)(GLenum, GLeglImageOES);
typedef void (GL_APIENTRY *PFN_glEGLImageTargetRenderbufferStorageOES)(GLenum, GLeglImageOES);
typedef void (GL_APIENTRY *PFN_glBindFramebuffer)(GLenum, GLuint);
typedef void (GL_APIENTRY *PFN_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef void (GL_APIENTRY *PFN_glFramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
typedef void (GL_APIENTRY *PFN_glDeleteTextures)(GLsizei, const GLuint *);
typedef void (GL_APIENTRY *PFN_glDeleteRenderbuffers)(GLsizei, const GLuint *);
typedef void (GL_APIENTRY *PFN_glDeleteFramebuffers)(GLsizei, const GLuint *);
typedef void (GL_APIENTRY *PFN_glDrawArrays)(GLenum, GLint, GLsizei);
typedef void (GL_APIENTRY *PFN_glDrawElements)(GLenum, GLsizei, GLenum, const void *);
typedef void (GL_APIENTRY *PFN_glDrawRangeElements)(GLenum, GLuint, GLuint, GLsizei, GLenum, const void *);
typedef void (GL_APIENTRY *PFN_glDrawArraysInstanced)(GLenum, GLint, GLsizei, GLsizei);
typedef void (GL_APIENTRY *PFN_glDrawElementsInstanced)(GLenum, GLsizei, GLenum, const void *, GLsizei);
typedef void (GL_APIENTRY *PFN_glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
typedef void (GL_APIENTRY *PFN_glClear)(GLbitfield);

static _Atomic(PFN_eglCreateContext) r_eglCreateContext;
static _Atomic(PFN_eglGetCurrentContext) r_eglGetCurrentContext;
static _Atomic(PFN_eglMakeCurrent) r_eglMakeCurrent;
static _Atomic(PFN_eglDestroyContext) r_eglDestroyContext;
static _Atomic(PFN_eglCreateImageKHR) r_eglCreateImageKHR;
static _Atomic(PFN_eglCreateImage) r_eglCreateImage;
static _Atomic(PFN_eglDestroyImageKHR) r_eglDestroyImageKHR;
static _Atomic(PFN_eglDestroyImage) r_eglDestroyImage;
static _Atomic(PFN_eglCreateSyncKHR) r_eglCreateSyncKHR;
static _Atomic(PFN_eglCreateSync) r_eglCreateSync;
static _Atomic(PFN_eglDestroySyncKHR) r_eglDestroySyncKHR;
static _Atomic(PFN_eglDestroySync) r_eglDestroySync;
static _Atomic(PFN_eglClientWaitSyncKHR) r_eglClientWaitSyncKHR;
static _Atomic(PFN_eglClientWaitSync) r_eglClientWaitSync;
static _Atomic(PFN_eglWaitSyncKHR) r_eglWaitSyncKHR;
static _Atomic(PFN_eglWaitSync) r_eglWaitSync;
static _Atomic(PFN_eglGetSyncAttribKHR) r_eglGetSyncAttribKHR;
static _Atomic(PFN_eglGetSyncAttrib) r_eglGetSyncAttrib;
static _Atomic(PFN_eglDupNativeFenceFDANDROID) r_eglDupNativeFenceFDANDROID;

static _Atomic(PFN_glGetIntegerv) r_glGetIntegerv;
static _Atomic(PFN_glGetFramebufferAttachmentParameteriv) r_glGetFramebufferAttachmentParameteriv;
static _Atomic(PFN_glFlush) r_glFlush;
static _Atomic(PFN_glFinish) r_glFinish;
static _Atomic(PFN_glEGLImageTargetTexture2DOES) r_glEGLImageTargetTexture2DOES;
static _Atomic(PFN_glEGLImageTargetRenderbufferStorageOES) r_glEGLImageTargetRenderbufferStorageOES;
static _Atomic(PFN_glBindFramebuffer) r_glBindFramebuffer;
static _Atomic(PFN_glFramebufferTexture2D) r_glFramebufferTexture2D;
static _Atomic(PFN_glFramebufferRenderbuffer) r_glFramebufferRenderbuffer;
static _Atomic(PFN_glDeleteTextures) r_glDeleteTextures;
static _Atomic(PFN_glDeleteRenderbuffers) r_glDeleteRenderbuffers;
static _Atomic(PFN_glDeleteFramebuffers) r_glDeleteFramebuffers;
static _Atomic(PFN_glDrawArrays) r_glDrawArrays;
static _Atomic(PFN_glDrawElements) r_glDrawElements;
static _Atomic(PFN_glDrawRangeElements) r_glDrawRangeElements;
static _Atomic(PFN_glDrawArraysInstanced) r_glDrawArraysInstanced;
static _Atomic(PFN_glDrawElementsInstanced) r_glDrawElementsInstanced;
static _Atomic(PFN_glBlitFramebuffer) r_glBlitFramebuffer;
static _Atomic(PFN_glClear) r_glClear;

static void *resolve_gl_symbol(const char *name)
{
    void *fn = NULL;
    void *(*real_get_proc)(const char *);

    pthread_mutex_lock(&g_egl_lock);
    real_get_proc = g_real_get_proc;
    pthread_mutex_unlock(&g_egl_lock);

    if (real_get_proc)
        fn = real_get_proc(name);
    if (!fn)
        fn = dlsym(RTLD_DEFAULT, name);
    return fn;
}

static void ensure_core_gl(void)
{
    if (!atomic_load(&r_glGetIntegerv))
        atomic_store(&r_glGetIntegerv, (PFN_glGetIntegerv)resolve_gl_symbol("glGetIntegerv"));
    if (!atomic_load(&r_glGetFramebufferAttachmentParameteriv))
        atomic_store(&r_glGetFramebufferAttachmentParameteriv,
                     (PFN_glGetFramebufferAttachmentParameteriv)resolve_gl_symbol("glGetFramebufferAttachmentParameteriv"));
    if (!atomic_load(&r_glFlush))
        atomic_store(&r_glFlush, (PFN_glFlush)resolve_gl_symbol("glFlush"));
    if (!atomic_load(&r_glFinish))
        atomic_store(&r_glFinish, (PFN_glFinish)resolve_gl_symbol("glFinish"));
    if (!atomic_load(&r_eglGetCurrentContext))
        atomic_store(&r_eglGetCurrentContext, (PFN_eglGetCurrentContext)resolve_gl_symbol("eglGetCurrentContext"));
}

static EGLContext current_egl_ctx(void)
{
    if (tls_ctx != EGL_NO_CONTEXT)
        return tls_ctx;
    ensure_core_gl();
    PFN_eglGetCurrentContext fn = atomic_load(&r_eglGetCurrentContext);
    return fn ? fn() : EGL_NO_CONTEXT;
}

/* ---- Share group & context state (all *_locked require g_state_lock) ---- */
static void share_group_put_locked(struct s30_share_group *sg)
{
    if (!sg)
        return;
    if (--sg->ref <= 0) {
        for (int i = 0; i < MAX_TEX_SLOTS; i++)
            dmabuf_ref_put(sg->texs[i].ref);
        for (int i = 0; i < MAX_RBO_SLOTS; i++)
            dmabuf_ref_put(sg->rbos[i].ref);
        free(sg);
    }
}

static struct s30_ctx_state *find_ctx_locked(EGLContext c)
{
    if (c == EGL_NO_CONTEXT)
        return NULL;
    for (int i = 0; i < MAX_CTXS; i++) {
        if (g_ctxs[i].ctx == c)
            return &g_ctxs[i];
    }
    return NULL;
}

static struct s30_ctx_state *create_ctx_locked(EGLContext c, EGLContext share_ctx)
{
    if (c == EGL_NO_CONTEXT)
        return NULL;
    struct s30_ctx_state *existing = find_ctx_locked(c);
    if (existing)
        return existing;

    int free_idx = -1;
    for (int i = 0; i < MAX_CTXS; i++) {
        if (g_ctxs[i].ctx == EGL_NO_CONTEXT) {
            free_idx = i;
            break;
        }
    }
    if (free_idx < 0)
        return NULL;

    struct s30_share_group *sg = NULL;
    if (share_ctx != EGL_NO_CONTEXT) {
        struct s30_ctx_state *peer = find_ctx_locked(share_ctx);
        if (peer && peer->sg) {
            sg = peer->sg;
            sg->ref++;
        }
    }
    if (!sg) {
        sg = calloc(1, sizeof(*sg));
        if (!sg)
            return NULL;
        sg->ref = 1;
    }

    memset(&g_ctxs[free_idx], 0, sizeof(g_ctxs[free_idx]));
    g_ctxs[free_idx].ctx = c;
    g_ctxs[free_idx].sg = sg;
    return &g_ctxs[free_idx];
}

static struct s30_ctx_state *find_or_create_ctx_locked(EGLContext c)
{
    struct s30_ctx_state *cs = find_ctx_locked(c);
    return cs ? cs : create_ctx_locked(c, EGL_NO_CONTEXT);
}

static void slot_set(struct s30_obj_slot *arr, int cap, unsigned int *evict_cursor,
                     GLuint id, struct s30_dmabuf_ref *ref)
{
    int free_idx = -1;
    for (int i = 0; i < cap; i++) {
        if (arr[i].id == id) {
            dmabuf_ref_put(arr[i].ref);
            if (ref) {
                arr[i].ref = dmabuf_ref_get(ref);
            } else {
                arr[i].id = 0;
                arr[i].ref = NULL;
            }
            return;
        }
        if (free_idx < 0 && arr[i].id == 0)
            free_idx = i;
    }
    if (ref) {
        int idx = free_idx;
        if (idx < 0 && evict_cursor) {
            idx = (int)((*evict_cursor)++ % (unsigned int)cap);
            dmabuf_ref_put(arr[idx].ref);
        }
        if (idx >= 0) {
            arr[idx].id = id;
            arr[idx].ref = dmabuf_ref_get(ref);
        }
    }
}

static struct s30_dmabuf_ref *slot_find(struct s30_obj_slot *arr, int cap, GLuint id)
{
    if (!id)
        return NULL;
    for (int i = 0; i < cap; i++) {
        if (arr[i].id == id)
            return arr[i].ref;
    }
    return NULL;
}

static struct s30_dmabuf_ref *slot_take(struct s30_obj_slot *arr, int cap, GLuint id)
{
    if (!id)
        return NULL;
    for (int i = 0; i < cap; i++) {
        if (arr[i].id == id) {
            struct s30_dmabuf_ref *r = arr[i].ref;
            arr[i].id = 0;
            arr[i].ref = NULL;
            return r;
        }
    }
    return NULL;
}

static void record_dmabuf_image(EGLImage img, int fd)
{
    if (!img || fd < 0)
        return;
    struct s30_dmabuf_ref *r = dmabuf_ref_new(fd);
    if (!r)
        return;
    pthread_mutex_lock(&g_state_lock);
    int slot = -1;
    for (int i = 0; i < MAX_DMABUF_IMAGES; i++) {
        if (g_images[i].image == img) {
            dmabuf_ref_put(g_images[i].ref);
            g_images[i].ref = r;
            slot = i;
            break;
        }
        if (slot < 0 && g_images[i].image == EGL_NO_IMAGE)
            slot = i;
    }
    if (slot < 0) {
        slot = (int)(g_img_evict_cursor++ % MAX_DMABUF_IMAGES);
        dmabuf_ref_put(g_images[slot].ref);
        g_images[slot].image = img;
        g_images[slot].ref = r;
    } else if (g_images[slot].image != img) {
        g_images[slot].image = img;
        g_images[slot].ref = r;
    }
    pthread_mutex_unlock(&g_state_lock);
    log_stat("dmabuf_img", &g_cnt_img);
}

static struct s30_dmabuf_ref *take_dmabuf_image(EGLImage img)
{
    struct s30_dmabuf_ref *ref = NULL;
    if (!img)
        return NULL;
    pthread_mutex_lock(&g_state_lock);
    for (int i = 0; i < MAX_DMABUF_IMAGES; i++) {
        if (g_images[i].image == img) {
            ref = g_images[i].ref;
            g_images[i].image = EGL_NO_IMAGE;
            g_images[i].ref = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_state_lock);
    return ref;
}

static struct s30_dmabuf_ref *lookup_dmabuf_image_locked(EGLImage img)
{
    for (int i = 0; i < MAX_DMABUF_IMAGES; i++) {
        if (g_images[i].image == img)
            return g_images[i].ref;
    }
    return NULL;
}

static void mark_draw_on_current_fbo(void)
{
    EGLContext ctx;
    if (tls_in_hook)
        return;
    ctx = tls_ctx;
    if (ctx == EGL_NO_CONTEXT)
        return;
    pthread_mutex_lock(&g_state_lock);
    struct s30_ctx_state *cs = find_ctx_locked(ctx);
    if (cs && cs->draw_fbo) {
        struct s30_dmabuf_ref *r = slot_find(cs->fbos, MAX_FBO_SLOTS, cs->draw_fbo);
        if (r && r != cs->last_drawn) {
            dmabuf_ref_put(cs->last_drawn);
            cs->last_drawn = dmabuf_ref_get(r);
        }
    }
    pthread_mutex_unlock(&g_state_lock);
}

static struct s30_native_sync *find_our_sync_locked(EGLSync sync)
{
    uintptr_t p = (uintptr_t)sync;
    uintptr_t base = (uintptr_t)&g_syncs[0];
    uintptr_t end = (uintptr_t)&g_syncs[MAX_SYNCS];
    if (p < base || p >= end)
        return NULL;
    if ((p - base) % sizeof(g_syncs[0]) != 0)
        return NULL;
    struct s30_native_sync *s = (struct s30_native_sync *)sync;
    return s->in_use ? s : NULL;
}

/* Query currently bound FBO attachment via GL when direct-linked callers bypassed glBindFramebuffer/glDraw hooks */
static struct s30_dmabuf_ref *query_bound_fbo_dmabuf(EGLContext ctx)
{
    PFN_glGetIntegerv fn_get = atomic_load(&r_glGetIntegerv);
    PFN_glGetFramebufferAttachmentParameteriv fn_att =
        atomic_load(&r_glGetFramebufferAttachmentParameteriv);
    GLint cur_fbo = 0, att_type = GL_NONE, att_name = 0;
    struct s30_dmabuf_ref *ref = NULL;

    if (!fn_get || !fn_att || ctx == EGL_NO_CONTEXT)
        return NULL;

    tls_in_hook = 1;
    fn_get(GL_DRAW_FRAMEBUFFER_BINDING, &cur_fbo);
    if (cur_fbo != 0) {
        fn_att(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
               GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &att_type);
        if (att_type == GL_TEXTURE || att_type == GL_RENDERBUFFER) {
            fn_att(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                   GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &att_name);
        }
    }
    tls_in_hook = 0;

    if (cur_fbo == 0 || att_name == 0)
        return NULL;

    pthread_mutex_lock(&g_state_lock);
    struct s30_ctx_state *cs = find_ctx_locked(ctx);
    if (cs && cs->sg) {
        if (att_type == GL_TEXTURE)
            ref = dmabuf_ref_get(slot_find(cs->sg->texs, MAX_TEX_SLOTS, (GLuint)att_name));
        else if (att_type == GL_RENDERBUFFER)
            ref = dmabuf_ref_get(slot_find(cs->sg->rbos, MAX_RBO_SLOTS, (GLuint)att_name));
    }
    pthread_mutex_unlock(&g_state_lock);
    return ref;
}

static EGLSync create_native_fence_sync_common(int in_fd)
{
    int sync_fd = -1;

    if (in_fd >= 0) {
        sync_fd = in_fd; /* EGL takes ownership of passed fd on success */
        log_stat("sync_in", &g_cnt_sync_in);
    } else {
        ensure_core_gl();
        EGLContext ctx = current_egl_ctx();
        PFN_glFlush fn_flush = atomic_load(&r_glFlush);
        PFN_glFinish fn_finish = atomic_load(&r_glFinish);
        struct s30_dmabuf_ref *target_ref = NULL;
        int from_query = 0;

        pthread_mutex_lock(&g_state_lock);
        struct s30_ctx_state *cs = find_ctx_locked(ctx);
        if (cs) {
            if (cs->last_drawn) {
                target_ref = cs->last_drawn;
                cs->last_drawn = NULL; /* take ownership */
            } else if (cs->draw_fbo) {
                target_ref = dmabuf_ref_get(slot_find(cs->fbos, MAX_FBO_SLOTS, cs->draw_fbo));
            }
        }
        pthread_mutex_unlock(&g_state_lock);

        if (!target_ref) {
            target_ref = query_bound_fbo_dmabuf(ctx);
            if (target_ref)
                from_query = 1;
        }

        if (fn_flush) {
            tls_in_hook = 1;
            fn_flush();
            tls_in_hook = 0;
            log_stat("flush_on_sync", &g_cnt_flush);
        }

        if (target_ref) {
            sync_fd = export_sync_file_from_dmabuf(target_ref->fd);
            dmabuf_ref_put(target_ref);
            if (sync_fd >= 0) {
                if (from_query)
                    log_stat("sync_query", &g_cnt_sync_query);
                else
                    log_stat("sync_dmabuf", &g_cnt_sync_dmabuf);
            }
        }

        if (sync_fd < 0) {
            if (fn_finish) {
                tls_in_hook = 1;
                fn_finish();
                tls_in_hook = 0;
            }
            pthread_mutex_lock(&g_state_lock);
            if (ctx != EGL_NO_CONTEXT && fn_finish) {
                int saved_errno = errno;
                sync_fd = kwin_completed_fence_locked();
                errno = saved_errno;
            }
            int dummy_fd = sync_fd >= 0 ? -1 : get_dummy_dmabuf_fd_locked();
            struct s30_dmabuf_ref *any_ref = NULL;
            if (sync_fd < 0 && dummy_fd < 0) {
                for (int i = 0; i < MAX_DMABUF_IMAGES; i++) {
                    if (g_images[i].ref && g_images[i].ref->fd >= 0) {
                        any_ref = dmabuf_ref_get(g_images[i].ref);
                        break;
                    }
                }
            }
            pthread_mutex_unlock(&g_state_lock);
            if (sync_fd >= 0) {
                log_stat("kwin_idle", &g_cnt_kwin_idle);
            } else if (dummy_fd >= 0) {
                sync_fd = export_sync_file_from_dmabuf(dummy_fd);
            } else if (any_ref) {
                sync_fd = export_sync_file_from_dmabuf(any_ref->fd);
                dmabuf_ref_put(any_ref);
            }
            log_stat("sync_fallback", &g_cnt_sync_fallback);
        }
    }

    if (sync_fd < 0)
        return EGL_NO_SYNC_KHR;

    pthread_mutex_lock(&g_state_lock);
    struct s30_native_sync *slot = NULL;
    for (int i = 0; i < MAX_SYNCS; i++) {
        if (!g_syncs[i].in_use) {
            g_syncs[i].in_use = 1;
            g_syncs[i].sync_fd = sync_fd;
            slot = &g_syncs[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_state_lock);

    if (!slot) {
        if (in_fd < 0)
            close(sync_fd);
        return EGL_NO_SYNC_KHR;
    }
    return (EGLSync)slot;
}

typedef void (*s30_set_error_fn)(EGLint);
static _Atomic(s30_set_error_fn) s30_set_error;

static EGLint sync_error(EGLint code)
{
    s30_set_error_fn set = atomic_load(&s30_set_error);
    if (set)
        set(code);
    return EGL_FALSE;
}

/* POLLIN also wakes on a completed fence carrying an error. In particular,
 * never report a failed GPU job or an invalid fd as successful completion. */
static EGLint poll_sync_fd(int fd, uint64_t timeout_ns)
{
    const int finite = timeout_ns != EGL_FOREVER_KHR;
    struct timespec start = {0};
    uint64_t left = timeout_ns;
    if (fd < 0)
        return EGL_FALSE;
    if (finite && timeout_ns && clock_gettime(CLOCK_MONOTONIC, &start))
        return EGL_FALSE;
    for (;;) {
        uint64_t ms = left / 1000000ULL + (left % 1000000ULL != 0);
        int timeout = !finite ? -1 : ms > INT_MAX ? INT_MAX : (int)ms;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int r = poll(&pfd, 1, timeout);
        if (r > 0) {
            struct sync_file_info info = {0};
            if (pfd.revents != POLLIN || ioctl(fd, SYNC_IOC_FILE_INFO, &info) != 0 ||
                info.status != 1)
                return EGL_FALSE;
            return EGL_CONDITION_SATISFIED_KHR;
        }
        if (r == 0 && ms <= INT_MAX)
            return EGL_TIMEOUT_EXPIRED_KHR;
        if (r < 0 && errno != EINTR)
            return EGL_FALSE;
        if (finite) {
            struct timespec now;
            if (!timeout_ns)
                return EGL_TIMEOUT_EXPIRED_KHR;
            if (clock_gettime(CLOCK_MONOTONIC, &now))
                return EGL_FALSE;
            uint64_t elapsed = (uint64_t)(now.tv_sec - start.tv_sec) * 1000000000ULL
                             + now.tv_nsec - start.tv_nsec;
            if (elapsed >= timeout_ns)
                return EGL_TIMEOUT_EXPIRED_KHR;
            left = timeout_ns - elapsed;
        }
    }
}

/* ---- Hooked EGL entrypoints ---- */
static EGLContext EGLAPIENTRY h_eglCreateContext(EGLDisplay dpy, EGLConfig cfg, EGLContext share, const EGLint *attribs)
{
    EGLContext ctx = atomic_load(&r_eglCreateContext)(dpy, cfg, share, attribs);
    if (ctx != EGL_NO_CONTEXT) {
        pthread_mutex_lock(&g_state_lock);
        create_ctx_locked(ctx, share);
        pthread_mutex_unlock(&g_state_lock);
    }
    return ctx;
}

static EGLBoolean EGLAPIENTRY h_eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
    EGLBoolean ok = atomic_load(&r_eglMakeCurrent)(dpy, draw, read, ctx);
    if (ok) {
        tls_ctx = ctx;
        if (ctx != EGL_NO_CONTEXT) {
            pthread_mutex_lock(&g_state_lock);
            find_or_create_ctx_locked(ctx);
            pthread_mutex_unlock(&g_state_lock);
        }
    }
    return ok;
}

static EGLBoolean EGLAPIENTRY h_eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
{
    EGLBoolean ok = atomic_load(&r_eglDestroyContext)(dpy, ctx);
    if (ok && ctx != EGL_NO_CONTEXT) {
        if (tls_ctx == ctx)
            tls_ctx = EGL_NO_CONTEXT;
        pthread_mutex_lock(&g_state_lock);
        for (int i = 0; i < MAX_CTXS; i++) {
            if (g_ctxs[i].ctx == ctx) {
                for (int j = 0; j < MAX_FBO_SLOTS; j++)
                    dmabuf_ref_put(g_ctxs[i].fbos[j].ref);
                dmabuf_ref_put(g_ctxs[i].last_drawn);
                share_group_put_locked(g_ctxs[i].sg);
                memset(&g_ctxs[i], 0, sizeof(g_ctxs[i]));
                break;
            }
        }
        pthread_mutex_unlock(&g_state_lock);
    }
    return ok;
}

static EGLImageKHR EGLAPIENTRY h_eglCreateImageKHR(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buf, const EGLint *attribs)
{
    EGLImageKHR img = atomic_load(&r_eglCreateImageKHR)(dpy, ctx, target, buf, attribs);
    if (img != EGL_NO_IMAGE_KHR && target == EGL_LINUX_DMA_BUF_EXT && attribs) {
        for (int i = 0; attribs[i] != EGL_NONE; i += 2) {
            if (attribs[i] == EGL_DMA_BUF_PLANE0_FD_EXT) {
                record_dmabuf_image((EGLImage)img, attribs[i + 1]);
                break;
            }
        }
    }
    return img;
}

static EGLImage EGLAPIENTRY h_eglCreateImage(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buf, const EGLAttrib *attribs)
{
    EGLImage img = atomic_load(&r_eglCreateImage)(dpy, ctx, target, buf, attribs);
    if (img != EGL_NO_IMAGE && target == EGL_LINUX_DMA_BUF_EXT && attribs) {
        for (int i = 0; attribs[i] != EGL_NONE; i += 2) {
            if (attribs[i] == EGL_DMA_BUF_PLANE0_FD_EXT) {
                record_dmabuf_image(img, (int)attribs[i + 1]);
                break;
            }
        }
    }
    return img;
}

static EGLBoolean EGLAPIENTRY h_eglDestroyImageKHR(EGLDisplay dpy, EGLImageKHR img)
{
    struct s30_dmabuf_ref *ref = take_dmabuf_image((EGLImage)img);
    if (ref && atomic_load_explicit(&ref->ref, memory_order_acquire) == 1)
        wait_dmabuf_idle_before_destroy(ref->fd);
    EGLBoolean ok = atomic_load(&r_eglDestroyImageKHR)(dpy, img);
    dmabuf_ref_put(ref);
    return ok;
}

static EGLBoolean EGLAPIENTRY h_eglDestroyImage(EGLDisplay dpy, EGLImage img)
{
    struct s30_dmabuf_ref *ref = take_dmabuf_image(img);
    if (ref && atomic_load_explicit(&ref->ref, memory_order_acquire) == 1)
        wait_dmabuf_idle_before_destroy(ref->fd);
    EGLBoolean ok = atomic_load(&r_eglDestroyImage)(dpy, img);
    dmabuf_ref_put(ref);
    return ok;
}

static EGLSyncKHR EGLAPIENTRY h_eglCreateSyncKHR(EGLDisplay dpy, EGLenum type, const EGLint *attribs)
{
    if (type == EGL_SYNC_NATIVE_FENCE_ANDROID) {
        int in_fd = EGL_NO_NATIVE_FENCE_FD_ANDROID;
        if (attribs) {
            for (int i = 0; attribs[i] != EGL_NONE; i += 2) {
                if (attribs[i] == EGL_SYNC_NATIVE_FENCE_FD_ANDROID)
                    in_fd = attribs[i + 1];
            }
        }
        return (EGLSyncKHR)create_native_fence_sync_common(in_fd);
    }
    return atomic_load(&r_eglCreateSyncKHR)(dpy, type, attribs);
}

static EGLSync EGLAPIENTRY h_eglCreateSync(EGLDisplay dpy, EGLenum type, const EGLAttrib *attribs)
{
    if (type == EGL_SYNC_NATIVE_FENCE_ANDROID) {
        int in_fd = EGL_NO_NATIVE_FENCE_FD_ANDROID;
        if (attribs) {
            for (int i = 0; attribs[i] != EGL_NONE; i += 2) {
                if (attribs[i] == EGL_SYNC_NATIVE_FENCE_FD_ANDROID)
                    in_fd = (int)attribs[i + 1];
            }
        }
        return create_native_fence_sync_common(in_fd);
    }
    return atomic_load(&r_eglCreateSync)(dpy, type, attribs);
}

static EGLint EGLAPIENTRY h_eglDupNativeFenceFDANDROID(EGLDisplay dpy, EGLSyncKHR sync)
{
    int fd = -1;
    int ours = 0;
    pthread_mutex_lock(&g_state_lock);
    struct s30_native_sync *s = find_our_sync_locked((EGLSync)sync);
    if (s) {
        ours = 1;
        if (s->sync_fd >= 0)
            fd = fcntl(s->sync_fd, F_DUPFD_CLOEXEC, 0);
    }
    pthread_mutex_unlock(&g_state_lock);
    if (ours) {
        log_stat("dup_fd", &g_cnt_dup);
        return fd;
    }
    PFN_eglDupNativeFenceFDANDROID fn = atomic_load(&r_eglDupNativeFenceFDANDROID);
    return fn ? fn(dpy, sync) : EGL_NO_NATIVE_FENCE_FD_ANDROID;
}

static EGLBoolean destroy_our_sync(EGLSync sync)
{
    int fd = -1;
    int ours = 0;
    pthread_mutex_lock(&g_state_lock);
    struct s30_native_sync *s = find_our_sync_locked(sync);
    if (s) {
        fd = s->sync_fd;
        s->sync_fd = -1;
        s->in_use = 0;
        ours = 1;
    }
    pthread_mutex_unlock(&g_state_lock);
    if (ours) {
        if (fd >= 0)
            close(fd);
        return EGL_TRUE;
    }
    return EGL_FALSE;
}

static EGLBoolean EGLAPIENTRY h_eglDestroySyncKHR(EGLDisplay dpy, EGLSyncKHR sync)
{
    if (destroy_our_sync((EGLSync)sync))
        return EGL_TRUE;
    return atomic_load(&r_eglDestroySyncKHR)(dpy, sync);
}

static EGLBoolean EGLAPIENTRY h_eglDestroySync(EGLDisplay dpy, EGLSync sync)
{
    if (destroy_our_sync(sync))
        return EGL_TRUE;
    return atomic_load(&r_eglDestroySync)(dpy, sync);
}

static EGLint client_wait_our_sync(EGLSync sync, EGLint flags, uint64_t timeout, int *handled)
{
    int fd = -1;
    *handled = 0;
    pthread_mutex_lock(&g_state_lock);
    struct s30_native_sync *s = find_our_sync_locked(sync);
    if (s) {
        *handled = 1;
        fd = (s->sync_fd >= 0) ? fcntl(s->sync_fd, F_DUPFD_CLOEXEC, 0) : -1;
    }
    pthread_mutex_unlock(&g_state_lock);
    if (!*handled)
        return EGL_FALSE;
    if (flags & ~EGL_SYNC_FLUSH_COMMANDS_BIT_KHR) {
        if (fd >= 0)
            close(fd);
        return sync_error(EGL_BAD_PARAMETER);
    }
    if (fd < 0)
        return sync_error(EGL_BAD_ALLOC);
    if (flags & EGL_SYNC_FLUSH_COMMANDS_BIT_KHR) {
        ensure_core_gl();
        PFN_glFlush fn_flush = atomic_load(&r_glFlush);
        if (fn_flush) {
            tls_in_hook = 1;
            fn_flush();
            tls_in_hook = 0;
        }
    }
    EGLint res = poll_sync_fd(fd, timeout);
    close(fd);
    return res == EGL_FALSE ? sync_error(EGL_BAD_ACCESS) : res;
}

static EGLint EGLAPIENTRY h_eglClientWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint flags, EGLTimeKHR timeout)
{
    int handled = 0;
    EGLint res = client_wait_our_sync((EGLSync)sync, flags, (uint64_t)timeout, &handled);
    if (handled)
        return res;
    return atomic_load(&r_eglClientWaitSyncKHR)(dpy, sync, flags, timeout);
}

static EGLint EGLAPIENTRY h_eglClientWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout)
{
    int handled = 0;
    EGLint res = client_wait_our_sync(sync, flags, (uint64_t)timeout, &handled);
    if (handled)
        return res;
    return atomic_load(&r_eglClientWaitSync)(dpy, sync, flags, timeout);
}

/* Ownership and success are independent. A vendor must never be given a
 * private sync handle, even if a duplicate cannot be made or the wait fails. */
static EGLBoolean server_wait_our_sync(EGLSync sync, EGLint flags, int *handled)
{
    if (flags) {
        pthread_mutex_lock(&g_state_lock);
        *handled = find_our_sync_locked(sync) != NULL;
        pthread_mutex_unlock(&g_state_lock);
        return *handled ? sync_error(EGL_BAD_PARAMETER) : EGL_FALSE;
    }
    EGLint result = client_wait_our_sync(sync, 0, 5000000000ULL, handled);
    if (!*handled)
        return EGL_FALSE;
    log_stat("wait_sync", &g_cnt_wait);
    if (result == EGL_TIMEOUT_EXPIRED_KHR)
        return sync_error(EGL_BAD_ACCESS);
    return result == EGL_CONDITION_SATISFIED_KHR ? EGL_TRUE : EGL_FALSE;
}

static EGLint EGLAPIENTRY h_eglWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint flags)
{
    int handled;
    EGLBoolean ok = server_wait_our_sync((EGLSync)sync, flags, &handled);
    if (handled)
        return ok;
    return atomic_load(&r_eglWaitSyncKHR)(dpy, sync, flags);
}

static EGLBoolean EGLAPIENTRY h_eglWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags)
{
    int handled;
    EGLBoolean ok = server_wait_our_sync(sync, flags, &handled);
    if (handled)
        return ok;
    return atomic_load(&r_eglWaitSync)(dpy, sync, flags);
}

static EGLBoolean get_our_sync_attrib(EGLSync sync, EGLint attr, intptr_t *val, int *handled)
{
    int fd = -1;
    pthread_mutex_lock(&g_state_lock);
    struct s30_native_sync *s = find_our_sync_locked(sync);
    *handled = s != NULL;
    if (s && val && attr == EGL_SYNC_STATUS_KHR && s->sync_fd >= 0)
        fd = fcntl(s->sync_fd, F_DUPFD_CLOEXEC, 0);
    pthread_mutex_unlock(&g_state_lock);
    if (!*handled)
        return EGL_FALSE;
    if (!val)
        return sync_error(EGL_BAD_PARAMETER);
    if (attr == EGL_SYNC_TYPE_KHR) {
        *val = EGL_SYNC_NATIVE_FENCE_ANDROID;
    } else if (attr == EGL_SYNC_CONDITION_KHR) {
        *val = EGL_SYNC_PRIOR_COMMANDS_COMPLETE_KHR;
    } else if (attr == EGL_SYNC_STATUS_KHR) {
        if (fd < 0)
            return sync_error(EGL_BAD_ALLOC);
        EGLint status = poll_sync_fd(fd, 0);
        close(fd);
        if (status == EGL_FALSE)
            return sync_error(EGL_BAD_ACCESS);
        *val = status == EGL_CONDITION_SATISFIED_KHR ? EGL_SIGNALED_KHR : EGL_UNSIGNALED_KHR;
    } else {
        return sync_error(EGL_BAD_ATTRIBUTE);
    }
    return EGL_TRUE;
}

static EGLBoolean EGLAPIENTRY h_eglGetSyncAttribKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint attr, EGLint *val)
{
    intptr_t out = 0;
    int handled;
    EGLBoolean ok = get_our_sync_attrib((EGLSync)sync, attr, val ? &out : NULL, &handled);
    if (!handled)
        return atomic_load(&r_eglGetSyncAttribKHR)(dpy, sync, attr, val);
    if (ok)
        *val = (EGLint)out;
    return ok;
}

static EGLBoolean EGLAPIENTRY h_eglGetSyncAttrib(EGLDisplay dpy, EGLSync sync, EGLint attr, EGLAttrib *val)
{
    intptr_t out = 0;
    int handled;
    EGLBoolean ok = get_our_sync_attrib(sync, attr, val ? &out : NULL, &handled);
    if (!handled)
        return atomic_load(&r_eglGetSyncAttrib)(dpy, sync, attr, val);
    if (ok)
        *val = (EGLAttrib)out;
    return ok;
}

/* ---- Hooked GL tracking (lightweight metadata only; no per-draw flush) ---- */
static void GL_APIENTRY h_glEGLImageTargetTexture2DOES(GLenum target, GLeglImageOES img)
{
    atomic_load(&r_glEGLImageTargetTexture2DOES)(target, img);
    if (target != GL_TEXTURE_2D || !img)
        return;
    EGLContext ctx = current_egl_ctx();
    if (ctx == EGL_NO_CONTEXT)
        return;
    ensure_core_gl();
    PFN_glGetIntegerv fn_get = atomic_load(&r_glGetIntegerv);
    if (!fn_get)
        return;
    GLint tex = 0;
    fn_get(GL_TEXTURE_BINDING_2D, &tex);
    if (!tex)
        return;
    pthread_mutex_lock(&g_state_lock);
    struct s30_dmabuf_ref *r = lookup_dmabuf_image_locked((EGLImage)img);
    struct s30_ctx_state *cs = find_or_create_ctx_locked(ctx);
    if (cs && cs->sg)
        slot_set(cs->sg->texs, MAX_TEX_SLOTS, &cs->sg->tex_evict, (GLuint)tex, r);
    pthread_mutex_unlock(&g_state_lock);
}

static void GL_APIENTRY h_glEGLImageTargetRenderbufferStorageOES(GLenum target, GLeglImageOES img)
{
    atomic_load(&r_glEGLImageTargetRenderbufferStorageOES)(target, img);
    if (target != GL_RENDERBUFFER || !img)
        return;
    EGLContext ctx = current_egl_ctx();
    if (ctx == EGL_NO_CONTEXT)
        return;
    ensure_core_gl();
    PFN_glGetIntegerv fn_get = atomic_load(&r_glGetIntegerv);
    if (!fn_get)
        return;
    GLint rbo = 0;
    fn_get(GL_RENDERBUFFER_BINDING, &rbo);
    if (!rbo)
        return;
    pthread_mutex_lock(&g_state_lock);
    struct s30_dmabuf_ref *r = lookup_dmabuf_image_locked((EGLImage)img);
    struct s30_ctx_state *cs = find_or_create_ctx_locked(ctx);
    if (cs && cs->sg)
        slot_set(cs->sg->rbos, MAX_RBO_SLOTS, &cs->sg->rbo_evict, (GLuint)rbo, r);
    pthread_mutex_unlock(&g_state_lock);
}

static void GL_APIENTRY h_glBindFramebuffer(GLenum target, GLuint fbo)
{
    atomic_load(&r_glBindFramebuffer)(target, fbo);
    if (target == GL_READ_FRAMEBUFFER)
        return;
    EGLContext ctx = current_egl_ctx();
    if (ctx == EGL_NO_CONTEXT)
        return;
    pthread_mutex_lock(&g_state_lock);
    struct s30_ctx_state *cs = find_or_create_ctx_locked(ctx);
    if (cs)
        cs->draw_fbo = fbo;
    pthread_mutex_unlock(&g_state_lock);
}

static void GL_APIENTRY h_glFramebufferTexture2D(GLenum target, GLenum att, GLenum textarget, GLuint tex, GLint level)
{
    atomic_load(&r_glFramebufferTexture2D)(target, att, textarget, tex, level);
    if (target == GL_READ_FRAMEBUFFER || att != GL_COLOR_ATTACHMENT0)
        return;
    EGLContext ctx = current_egl_ctx();
    if (ctx == EGL_NO_CONTEXT)
        return;
    pthread_mutex_lock(&g_state_lock);
    struct s30_ctx_state *cs = find_or_create_ctx_locked(ctx);
    if (cs && cs->sg && cs->draw_fbo) {
        struct s30_dmabuf_ref *r =
            (textarget == GL_TEXTURE_2D && tex) ? slot_find(cs->sg->texs, MAX_TEX_SLOTS, tex) : NULL;
        slot_set(cs->fbos, MAX_FBO_SLOTS, &cs->fbo_evict, cs->draw_fbo, r);
    }
    pthread_mutex_unlock(&g_state_lock);
}

static void GL_APIENTRY h_glFramebufferRenderbuffer(GLenum target, GLenum att, GLenum rbotarget, GLuint rbo)
{
    atomic_load(&r_glFramebufferRenderbuffer)(target, att, rbotarget, rbo);
    if (target == GL_READ_FRAMEBUFFER || att != GL_COLOR_ATTACHMENT0)
        return;
    EGLContext ctx = current_egl_ctx();
    if (ctx == EGL_NO_CONTEXT)
        return;
    pthread_mutex_lock(&g_state_lock);
    struct s30_ctx_state *cs = find_or_create_ctx_locked(ctx);
    if (cs && cs->sg && cs->draw_fbo) {
        struct s30_dmabuf_ref *r =
            (rbotarget == GL_RENDERBUFFER && rbo) ? slot_find(cs->sg->rbos, MAX_RBO_SLOTS, rbo) : NULL;
        slot_set(cs->fbos, MAX_FBO_SLOTS, &cs->fbo_evict, cs->draw_fbo, r);
    }
    pthread_mutex_unlock(&g_state_lock);
}

static void clear_last_drawn_ref_locked(struct s30_share_group *sg, struct s30_dmabuf_ref *r)
{
    if (!r)
        return;
    for (int i = 0; i < MAX_CTXS; i++) {
        if (g_ctxs[i].ctx != EGL_NO_CONTEXT && g_ctxs[i].sg == sg &&
            g_ctxs[i].last_drawn == r) {
            dmabuf_ref_put(g_ctxs[i].last_drawn);
            g_ctxs[i].last_drawn = NULL;
        }
    }
}

static void GL_APIENTRY h_glDeleteTextures(GLsizei n, const GLuint *ids)
{
    struct s30_dmabuf_ref *pending[32];
    int npend = 0;

    if (ids && n > 0) {
        EGLContext ctx = current_egl_ctx();
        if (ctx != EGL_NO_CONTEXT) {
            pthread_mutex_lock(&g_state_lock);
            struct s30_ctx_state *cs = find_ctx_locked(ctx);
            if (cs && cs->sg) {
                for (GLsizei i = 0; i < n; i++) {
                    if (!ids[i])
                        continue;
                    struct s30_dmabuf_ref *r = slot_take(cs->sg->texs, MAX_TEX_SLOTS, ids[i]);
                    if (r) {
                        clear_last_drawn_ref_locked(cs->sg, r);
                        if (npend < 32)
                            pending[npend++] = r;
                        else
                            dmabuf_ref_put(r);
                    }
                }
            }
            pthread_mutex_unlock(&g_state_lock);
        }
    }
    for (int i = 0; i < npend; i++) {
        if (atomic_load_explicit(&pending[i]->ref, memory_order_acquire) == 1)
            wait_dmabuf_idle_before_destroy(pending[i]->fd);
    }

    atomic_load(&r_glDeleteTextures)(n, ids);

    for (int i = 0; i < npend; i++)
        dmabuf_ref_put(pending[i]);
}

static void GL_APIENTRY h_glDeleteRenderbuffers(GLsizei n, const GLuint *ids)
{
    struct s30_dmabuf_ref *pending[32];
    int npend = 0;

    if (ids && n > 0) {
        EGLContext ctx = current_egl_ctx();
        if (ctx != EGL_NO_CONTEXT) {
            pthread_mutex_lock(&g_state_lock);
            struct s30_ctx_state *cs = find_ctx_locked(ctx);
            if (cs && cs->sg) {
                for (GLsizei i = 0; i < n; i++) {
                    if (!ids[i])
                        continue;
                    struct s30_dmabuf_ref *r = slot_take(cs->sg->rbos, MAX_RBO_SLOTS, ids[i]);
                    if (r) {
                        clear_last_drawn_ref_locked(cs->sg, r);
                        if (npend < 32)
                            pending[npend++] = r;
                        else
                            dmabuf_ref_put(r);
                    }
                }
            }
            pthread_mutex_unlock(&g_state_lock);
        }
    }
    for (int i = 0; i < npend; i++) {
        if (atomic_load_explicit(&pending[i]->ref, memory_order_acquire) == 1)
            wait_dmabuf_idle_before_destroy(pending[i]->fd);
    }

    atomic_load(&r_glDeleteRenderbuffers)(n, ids);

    for (int i = 0; i < npend; i++)
        dmabuf_ref_put(pending[i]);
}

static void GL_APIENTRY h_glDeleteFramebuffers(GLsizei n, const GLuint *ids)
{
    atomic_load(&r_glDeleteFramebuffers)(n, ids);
    if (!ids || n <= 0)
        return;
    EGLContext ctx = current_egl_ctx();
    if (ctx == EGL_NO_CONTEXT)
        return;
    pthread_mutex_lock(&g_state_lock);
    struct s30_ctx_state *cs = find_ctx_locked(ctx);
    if (cs) {
        for (GLsizei i = 0; i < n; i++) {
            if (ids[i]) {
                if (cs->draw_fbo == ids[i]) cs->draw_fbo = 0;
                struct s30_dmabuf_ref *r = slot_take(cs->fbos, MAX_FBO_SLOTS, ids[i]);
                if (r) {
                    if (cs->last_drawn == r) {
                        dmabuf_ref_put(cs->last_drawn);
                        cs->last_drawn = NULL;
                    }
                    dmabuf_ref_put(r);
                }
            }
        }
    }
    pthread_mutex_unlock(&g_state_lock);
}

static void GL_APIENTRY h_glDrawArrays(GLenum m, GLint f, GLsizei c)
{
    atomic_load(&r_glDrawArrays)(m, f, c);
    mark_draw_on_current_fbo();
}

static void GL_APIENTRY h_glDrawElements(GLenum m, GLsizei c, GLenum t, const void *p)
{
    atomic_load(&r_glDrawElements)(m, c, t, p);
    mark_draw_on_current_fbo();
}

static void GL_APIENTRY h_glDrawRangeElements(GLenum m, GLuint s, GLuint e, GLsizei c, GLenum t, const void *p)
{
    atomic_load(&r_glDrawRangeElements)(m, s, e, c, t, p);
    mark_draw_on_current_fbo();
}

static void GL_APIENTRY h_glDrawArraysInstanced(GLenum m, GLint f, GLsizei c, GLsizei ic)
{
    atomic_load(&r_glDrawArraysInstanced)(m, f, c, ic);
    mark_draw_on_current_fbo();
}

static void GL_APIENTRY h_glDrawElementsInstanced(GLenum m, GLsizei c, GLenum t, const void *p, GLsizei ic)
{
    atomic_load(&r_glDrawElementsInstanced)(m, c, t, p, ic);
    mark_draw_on_current_fbo();
}

static void GL_APIENTRY h_glBlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1,
                                            GLint dx0, GLint dy0, GLint dx1, GLint dy1,
                                            GLbitfield mask, GLenum filt)
{
    atomic_load(&r_glBlitFramebuffer)(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filt);
    mark_draw_on_current_fbo();
}

static void GL_APIENTRY h_glClear(GLbitfield mask)
{
    atomic_load(&r_glClear)(mask);
    mark_draw_on_current_fbo();
}

#define HOOK_PROC(name) \
    if (strcmp(procName, #name) == 0) { \
        PFN_##name fn = (PFN_##name)real_get_proc(procName); \
        if (!fn) return NULL; \
        atomic_store(&r_##name, fn); \
        return (void *)h_##name; \
    }

static void *guarded_get_proc_address(const char *procName)
{
    void *(*real_get_proc)(const char *);

    pthread_mutex_lock(&g_egl_lock);
    real_get_proc = g_real_get_proc;
    pthread_mutex_unlock(&g_egl_lock);

    if (!real_get_proc || !procName)
        return NULL;

    HOOK_PROC(eglCreateContext)
    HOOK_PROC(eglMakeCurrent)
    HOOK_PROC(eglDestroyContext)
    HOOK_PROC(eglCreateImageKHR)
    HOOK_PROC(eglCreateImage)
    HOOK_PROC(eglDestroyImageKHR)
    HOOK_PROC(eglDestroyImage)
    HOOK_PROC(eglCreateSyncKHR)
    HOOK_PROC(eglCreateSync)
    HOOK_PROC(eglDestroySyncKHR)
    HOOK_PROC(eglDestroySync)
    HOOK_PROC(eglClientWaitSyncKHR)
    HOOK_PROC(eglClientWaitSync)
    HOOK_PROC(eglWaitSyncKHR)
    HOOK_PROC(eglWaitSync)
    HOOK_PROC(eglGetSyncAttribKHR)
    HOOK_PROC(eglGetSyncAttrib)
    HOOK_PROC(eglDupNativeFenceFDANDROID)
    HOOK_PROC(glEGLImageTargetTexture2DOES)
    HOOK_PROC(glEGLImageTargetRenderbufferStorageOES)
    HOOK_PROC(glBindFramebuffer)
    HOOK_PROC(glFramebufferTexture2D)
    HOOK_PROC(glFramebufferRenderbuffer)
    HOOK_PROC(glDeleteTextures)
    HOOK_PROC(glDeleteRenderbuffers)
    HOOK_PROC(glDeleteFramebuffers)
    HOOK_PROC(glDrawArrays)
    HOOK_PROC(glDrawElements)
    HOOK_PROC(glDrawRangeElements)
    HOOK_PROC(glDrawArraysInstanced)
    HOOK_PROC(glDrawElementsInstanced)
    HOOK_PROC(glBlitFramebuffer)
    HOOK_PROC(glClear)

    return real_get_proc(procName);
}

#ifdef S30_WAYLAND_BRIDGE
static int wants_software(void)
{
    const char *sw = getenv("LIBGL_ALWAYS_SOFTWARE");
    return sw && (!strcasecmp(sw, "true") || !strcasecmp(sw, "yes") ||
                  !strcasecmp(sw, "on") || !strcmp(sw, "1"));
}

/* Only prefer the private bridge on unambiguous single-S30 systems. Leave
 * EGL device enumeration, X11, GBM and software selection to their vendors. */
static int single_s30(void)
{
    DIR *dir = opendir("/sys/class/drm");
    struct dirent *de;
    int found = 0;
    if (!dir)
        return 0;
    while ((de = readdir(dir))) {
        if (strncmp(de->d_name, "renderD", 7) || !mtgpu_name_has_digits_only(de->d_name + 7))
            continue;
        char path[PATH_MAX];
        unsigned vendor, device;
        snprintf(path, sizeof(path), "/sys/class/drm/%s/device/uevent", de->d_name);
        FILE *f = fopen(path, "re");
        int valid = 0;
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (sscanf(line, "PCI_ID=%x:%x", &vendor, &device) == 2) {
                    valid = vendor == 0x1ed5 && device == 0x0102;
                    break;
                }
            }
            fclose(f);
        }
        if (!valid || found || !mtgpu_drm_entry_is_mtgpu(de->d_name)) {
            found = 0;
            break;
        }
        found = 1;
    }
    closedir(dir);
    return found;
}

typedef EGLDisplay (*platform_fn)(EGLenum, void *, const EGLAttrib *);
static _Atomic(platform_fn) bridge_display;

static EGLDisplay wayland_display(EGLenum platform, void *native, const EGLAttrib *attr)
{
    const char *p = getenv("EGL_PLATFORM");
    if (platform == EGL_NONE && ((p && !strcmp(p, "wayland")) ||
                                 (!p && getenv("WAYLAND_DISPLAY") && !native)))
        platform = EGL_PLATFORM_WAYLAND_KHR;
    if (platform != EGL_PLATFORM_WAYLAND_KHR)
        return EGL_NO_DISPLAY;
    return atomic_load(&bridge_display)(platform, native, attr);
}
#endif

/**
 * GLVND vendor entrypoint guard: silently decline registration when mtgpu
 * is unavailable or fallback mode is active so libEGL falls back to Mesa.
 */
__attribute__((visibility("default")))
EGLBoolean __egl_Main(uint32_t version, const __EGLapiExports *exports,
                      __EGLvendorInfo *vendor, __EGLapiImports *imports)
{
    __PFNEGLMAINPROC real_main = NULL;
    EGLBoolean ok;

    if (!mtgpu_guard_is_active())
        return EGL_FALSE;
#ifdef S30_WAYLAND_BRIDGE
    if (wants_software() || !single_s30())
        return EGL_FALSE;
#endif

    pthread_mutex_lock(&g_egl_lock);
    if (!g_real_egl_main) {
        g_target_handle = dlopen(GUARD_TARGET_PATH, RTLD_LAZY | RTLD_LOCAL);
        if (g_target_handle) {
            g_real_egl_main = (__PFNEGLMAINPROC)dlsym(g_target_handle, __EGL_MAIN_PROTO_NAME);
            if (!g_real_egl_main) {
                dlclose(g_target_handle);
                g_target_handle = NULL;
            }
        }
    }
    real_main = g_real_egl_main;
    pthread_mutex_unlock(&g_egl_lock);

    if (!real_main)
        return EGL_FALSE;

    ok = real_main(version, exports, vendor, imports);
    if (ok && imports && imports->getProcAddress) {
        if (exports)
            atomic_store(&s30_set_error, exports->setEGLError);
        pthread_mutex_lock(&g_egl_lock);
        if (!g_real_get_proc)
            g_real_get_proc = imports->getProcAddress;
        pthread_mutex_unlock(&g_egl_lock);
        imports->getProcAddress = guarded_get_proc_address;
#ifdef S30_WAYLAND_BRIDGE
        if (imports->getPlatformDisplay && imports->getPlatformDisplay != wayland_display) {
            atomic_store(&bridge_display, imports->getPlatformDisplay);
            imports->getPlatformDisplay = wayland_display;
        }
#endif
    }
    return ok;
}
