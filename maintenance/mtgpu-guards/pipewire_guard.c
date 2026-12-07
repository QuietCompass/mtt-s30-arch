/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mtgpu_guard_common.h"

/**
 * Runtime libepoxy/EGL guard for KDE PipeWire consumers (krdpserver, plasmashell).
 *
 * When QtWayland runs on MTT S30 without native Wayland EGL WSI, GLVND hands
 * Qt a Mesa llvmpipe (or incomplete compat) EGLDisplay lacking a hardware DRM
 * device or working desktop-GL DMA-BUF readback. KPipeWire/VaapiUtils/DmaBufHandler
 * all access EGL through libepoxy, so redirecting those software/non-MTT displays
 * onto a lazy MTT Mesa Client GBM EGLDisplay on the active mtgpu render node
 * enables zero-copy h264_vaapi encoding and hardware DmaBufHandler readback while
 * stepping aside transparently whenever mtgpu is inactive or in fallback mode.
 */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_libegl = NULL;
static void *g_libgbm = NULL;

static int g_active_checked = 0;
static int g_active_cached = 0;

static int g_mtt_tried = 0;
static int g_mtt_drm_fd = -1;
static void *g_mtt_gbm = NULL;
static EGLDisplay g_mtt_dpy = EGL_NO_DISPLAY;
static EGLDisplay g_remapped_src_dpy = EGL_NO_DISPLAY;

static void *(*r_gbm_create_device)(int fd) = NULL;
static void (*r_gbm_device_destroy)(void *gbm) = NULL;

static __eglMustCastToProperFunctionPointerType (*r_eglGetProcAddress)(const char *) = NULL;
static EGLBoolean (*r_eglInitialize)(EGLDisplay, EGLint *, EGLint *) = NULL;
static EGLBoolean (*r_eglTerminate)(EGLDisplay) = NULL;
static EGLBoolean (*r_eglBindAPI)(EGLenum) = NULL;
static EGLBoolean (*r_eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *) = NULL;
static EGLContext (*r_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *) = NULL;
static EGLBoolean (*r_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = NULL;
static EGLBoolean (*r_eglDestroyContext)(EGLDisplay, EGLContext) = NULL;
static const char *(*r_eglQueryString)(EGLDisplay, EGLint) = NULL;
static EGLint (*r_eglGetError)(void) = NULL;
static EGLDisplay (*r_eglGetCurrentDisplay)(void) = NULL;
static EGLDisplay (*r_eglGetPlatformDisplay)(EGLenum, void *, const EGLAttrib *) = NULL;

static PFNEGLGETPLATFORMDISPLAYEXTPROC r_eglGetPlatformDisplayEXT = NULL;
static PFNEGLQUERYDISPLAYATTRIBEXTPROC r_eglQueryDisplayAttribEXT = NULL;
static PFNEGLQUERYDEVICESTRINGEXTPROC r_eglQueryDeviceStringEXT = NULL;
static PFNEGLCREATEIMAGEKHRPROC r_eglCreateImageKHR = NULL;
static PFNEGLDESTROYIMAGEKHRPROC r_eglDestroyImageKHR = NULL;
static PFNEGLCREATEIMAGEPROC r_eglCreateImage = NULL;
static PFNEGLDESTROYIMAGEPROC r_eglDestroyImage = NULL;
static PFNEGLQUERYDMABUFFORMATSEXTPROC r_eglQueryDmaBufFormatsEXT = NULL;
static PFNEGLQUERYDMABUFMODIFIERSEXTPROC r_eglQueryDmaBufModifiersEXT = NULL;

static void init_syms_locked(void)
{
    if (!g_libegl)
        g_libegl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_GLOBAL);

    if (g_libegl && !r_eglGetProcAddress) {
        r_eglGetProcAddress = (typeof(r_eglGetProcAddress))dlsym(g_libegl, "eglGetProcAddress");
        r_eglInitialize = (typeof(r_eglInitialize))dlsym(g_libegl, "eglInitialize");
        r_eglTerminate = (typeof(r_eglTerminate))dlsym(g_libegl, "eglTerminate");
        r_eglBindAPI = (typeof(r_eglBindAPI))dlsym(g_libegl, "eglBindAPI");
        r_eglChooseConfig = (typeof(r_eglChooseConfig))dlsym(g_libegl, "eglChooseConfig");
        r_eglCreateContext = (typeof(r_eglCreateContext))dlsym(g_libegl, "eglCreateContext");
        r_eglMakeCurrent = (typeof(r_eglMakeCurrent))dlsym(g_libegl, "eglMakeCurrent");
        r_eglDestroyContext = (typeof(r_eglDestroyContext))dlsym(g_libegl, "eglDestroyContext");
        r_eglQueryString = (typeof(r_eglQueryString))dlsym(g_libegl, "eglQueryString");
        r_eglGetError = (typeof(r_eglGetError))dlsym(g_libegl, "eglGetError");
        r_eglGetCurrentDisplay = (typeof(r_eglGetCurrentDisplay))dlsym(g_libegl, "eglGetCurrentDisplay");
        r_eglGetPlatformDisplay = (typeof(r_eglGetPlatformDisplay))dlsym(g_libegl, "eglGetPlatformDisplay");
        r_eglCreateImage = (typeof(r_eglCreateImage))dlsym(g_libegl, "eglCreateImage");
        r_eglDestroyImage = (typeof(r_eglDestroyImage))dlsym(g_libegl, "eglDestroyImage");

        if (r_eglGetProcAddress) {
            r_eglGetPlatformDisplayEXT = (PFNEGLGETPLATFORMDISPLAYEXTPROC)r_eglGetProcAddress("eglGetPlatformDisplayEXT");
            r_eglQueryDisplayAttribEXT = (PFNEGLQUERYDISPLAYATTRIBEXTPROC)r_eglGetProcAddress("eglQueryDisplayAttribEXT");
            r_eglQueryDeviceStringEXT = (PFNEGLQUERYDEVICESTRINGEXTPROC)r_eglGetProcAddress("eglQueryDeviceStringEXT");
            r_eglCreateImageKHR = (PFNEGLCREATEIMAGEKHRPROC)r_eglGetProcAddress("eglCreateImageKHR");
            r_eglDestroyImageKHR = (PFNEGLDESTROYIMAGEKHRPROC)r_eglGetProcAddress("eglDestroyImageKHR");
            r_eglQueryDmaBufFormatsEXT = (PFNEGLQUERYDMABUFFORMATSEXTPROC)r_eglGetProcAddress("eglQueryDmaBufFormatsEXT");
            r_eglQueryDmaBufModifiersEXT = (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)r_eglGetProcAddress("eglQueryDmaBufModifiersEXT");
        }
    }

    if (!g_libgbm) {
        g_libgbm = dlopen("libgbm.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (g_libgbm) {
            r_gbm_create_device = (typeof(r_gbm_create_device))dlsym(g_libgbm, "gbm_create_device");
            r_gbm_device_destroy = (typeof(r_gbm_device_destroy))dlsym(g_libgbm, "gbm_device_destroy");
        }
    }
}

static int guard_is_active_locked(void)
{
    if (!g_active_checked) {
        g_active_cached = mtgpu_guard_is_active();
        g_active_checked = 1;
    }
    return g_active_cached;
}

static EGLDisplay get_mtt_gbm_dpy_locked(void)
{
    char rnode[PATH_MAX];
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLint maj = 0, min = 0;

    if (g_mtt_tried)
        return g_mtt_dpy;
    g_mtt_tried = 1;

    init_syms_locked();
    if (!guard_is_active_locked() || !r_gbm_create_device || !r_eglGetPlatformDisplayEXT || !r_eglInitialize)
        return EGL_NO_DISPLAY;

    if (!mtgpu_guard_find_render_node(rnode, sizeof(rnode)))
        return EGL_NO_DISPLAY;

    g_mtt_drm_fd = open(rnode, O_RDWR | O_CLOEXEC);
    if (g_mtt_drm_fd < 0)
        return EGL_NO_DISPLAY;

    g_mtt_gbm = r_gbm_create_device(g_mtt_drm_fd);
    if (!g_mtt_gbm) {
        close(g_mtt_drm_fd);
        g_mtt_drm_fd = -1;
        return EGL_NO_DISPLAY;
    }

    dpy = r_eglGetPlatformDisplayEXT(EGL_PLATFORM_GBM_KHR, g_mtt_gbm, NULL);
    if (dpy != EGL_NO_DISPLAY && r_eglInitialize(dpy, &maj, &min)) {
        g_mtt_dpy = dpy;
        return g_mtt_dpy;
    }

    if (r_gbm_device_destroy)
        r_gbm_device_destroy(g_mtt_gbm);
    g_mtt_gbm = NULL;
    close(g_mtt_drm_fd);
    g_mtt_drm_fd = -1;
    return EGL_NO_DISPLAY;
}

static EGLDisplay maybe_remap_dpy(EGLDisplay dpy)
{
    const char *vendor;

    if (dpy == EGL_NO_DISPLAY)
        return EGL_NO_DISPLAY;

    pthread_mutex_lock(&g_lock);
    init_syms_locked();

    if (!guard_is_active_locked()) {
        pthread_mutex_unlock(&g_lock);
        return dpy;
    }

    if (dpy == g_mtt_dpy && g_mtt_dpy != EGL_NO_DISPLAY) {
        pthread_mutex_unlock(&g_lock);
        return dpy;
    }

    if (dpy == g_remapped_src_dpy && g_mtt_dpy != EGL_NO_DISPLAY) {
        EGLDisplay mtt = g_mtt_dpy;
        pthread_mutex_unlock(&g_lock);
        return mtt;
    }

    vendor = r_eglQueryString ? r_eglQueryString(dpy, EGL_VENDOR) : NULL;
    if (vendor && strcmp(vendor, "MTT Mesa Client") == 0) {
        pthread_mutex_unlock(&g_lock);
        return dpy;
    }

    /* Remap Mesa software/compat displays and uninitialized Wayland displays */
    if (!vendor || strcmp(vendor, "Mesa Project") == 0) {
        EGLDisplay mtt = get_mtt_gbm_dpy_locked();
        if (mtt != EGL_NO_DISPLAY) {
            g_remapped_src_dpy = dpy;
            pthread_mutex_unlock(&g_lock);
            return mtt;
        }
    }

    pthread_mutex_unlock(&g_lock);
    return dpy;
}

static bool ext_in_string(const char *exts, const char *target)
{
    size_t tlen;
    const char *p;

    if (!exts || !target)
        return false;

    tlen = strlen(target);
    p = exts;
    while (*p) {
        const char *end;
        while (*p == ' ')
            p++;
        if (!*p)
            break;
        end = p;
        while (*end && *end != ' ')
            end++;
        if ((size_t)(end - p) == tlen && memcmp(p, target, tlen) == 0)
            return true;
        p = end;
    }
    return false;
}

__attribute__((visibility("default")))
bool epoxy_has_egl_extension(EGLDisplay dpy, const char *extension)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    const char *(*qstr)(EGLDisplay, EGLint);

    pthread_mutex_lock(&g_lock);
    init_syms_locked();
    qstr = r_eglQueryString;
    pthread_mutex_unlock(&g_lock);

    if (!qstr || !extension)
        return false;
    if (md != EGL_NO_DISPLAY && ext_in_string(qstr(md, EGL_EXTENSIONS), extension))
        return true;
    return ext_in_string(qstr(EGL_NO_DISPLAY, EGL_EXTENSIONS), extension);
}

static void ensure_syms(void)
{
    pthread_mutex_lock(&g_lock);
    init_syms_locked();
    pthread_mutex_unlock(&g_lock);
}

static EGLBoolean my_eglInitialize(EGLDisplay dpy, EGLint *maj, EGLint *min)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglInitialize ? r_eglInitialize(md, maj, min) : EGL_FALSE;
}

static EGLBoolean my_eglTerminate(EGLDisplay dpy)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    /* Keep the shared singleton MTT GBM display alive across DmaBufHandler teardown. */
    if (md == g_mtt_dpy && g_mtt_dpy != EGL_NO_DISPLAY)
        return EGL_TRUE;
    return r_eglTerminate ? r_eglTerminate(md) : EGL_FALSE;
}

static EGLBoolean my_eglBindAPI(EGLenum api)
{
    ensure_syms();
    return r_eglBindAPI ? r_eglBindAPI(api) : EGL_FALSE;
}

static EGLBoolean my_eglChooseConfig(EGLDisplay dpy, const EGLint *attr, EGLConfig *cfgs, EGLint sz, EGLint *n)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglChooseConfig ? r_eglChooseConfig(md, attr, cfgs, sz, n) : EGL_FALSE;
}

static EGLContext my_eglCreateContext(EGLDisplay dpy, EGLConfig cfg, EGLContext share, const EGLint *attr)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglCreateContext ? r_eglCreateContext(md, cfg, share, attr) : EGL_NO_CONTEXT;
}

static EGLBoolean my_eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglMakeCurrent ? r_eglMakeCurrent(md, draw, read, ctx) : EGL_FALSE;
}

static EGLBoolean my_eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglDestroyContext ? r_eglDestroyContext(md, ctx) : EGL_FALSE;
}

static const char *my_eglQueryString(EGLDisplay dpy, EGLint name)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglQueryString ? r_eglQueryString(md, name) : NULL;
}

static EGLint my_eglGetError(void)
{
    ensure_syms();
    return r_eglGetError ? r_eglGetError() : EGL_NOT_INITIALIZED;
}

static EGLDisplay my_eglGetCurrentDisplay(void)
{
    ensure_syms();
    return r_eglGetCurrentDisplay ? r_eglGetCurrentDisplay() : EGL_NO_DISPLAY;
}

static EGLDisplay my_eglGetPlatformDisplay(EGLenum plat, void *native, const EGLAttrib *attr)
{
    ensure_syms();
    return r_eglGetPlatformDisplay ? r_eglGetPlatformDisplay(plat, native, attr) : EGL_NO_DISPLAY;
}

static EGLDisplay my_eglGetPlatformDisplayEXT(EGLenum plat, void *native, const EGLint *attr)
{
    ensure_syms();
    return r_eglGetPlatformDisplayEXT ? r_eglGetPlatformDisplayEXT(plat, native, attr) : EGL_NO_DISPLAY;
}

static EGLBoolean my_eglQueryDisplayAttribEXT(EGLDisplay dpy, EGLint attr, EGLAttrib *val)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglQueryDisplayAttribEXT ? r_eglQueryDisplayAttribEXT(md, attr, val) : EGL_FALSE;
}

static const char *my_eglQueryDeviceStringEXT(EGLDeviceEXT dev, EGLint name)
{
    ensure_syms();
    return r_eglQueryDeviceStringEXT ? r_eglQueryDeviceStringEXT(dev, name) : NULL;
}

static EGLImageKHR my_eglCreateImageKHR(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buf, const EGLint *attr)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglCreateImageKHR ? r_eglCreateImageKHR(md, ctx, target, buf, attr) : EGL_NO_IMAGE_KHR;
}

static EGLBoolean my_eglDestroyImageKHR(EGLDisplay dpy, EGLImageKHR img)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglDestroyImageKHR ? r_eglDestroyImageKHR(md, img) : EGL_FALSE;
}

static EGLImage my_eglCreateImage(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buf, const EGLAttrib *attr)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglCreateImage ? r_eglCreateImage(md, ctx, target, buf, attr) : EGL_NO_IMAGE;
}

static EGLBoolean my_eglDestroyImage(EGLDisplay dpy, EGLImage img)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglDestroyImage ? r_eglDestroyImage(md, img) : EGL_FALSE;
}

static EGLBoolean my_eglQueryDmaBufFormatsEXT(EGLDisplay dpy, EGLint max_formats, EGLint *formats, EGLint *num_formats)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglQueryDmaBufFormatsEXT ? r_eglQueryDmaBufFormatsEXT(md, max_formats, formats, num_formats) : EGL_FALSE;
}

static EGLBoolean my_eglQueryDmaBufModifiersEXT(EGLDisplay dpy, EGLint format, EGLint max_mods, EGLuint64KHR *mods, EGLBoolean *external_only, EGLint *num_mods)
{
    EGLDisplay md = maybe_remap_dpy(dpy);
    ensure_syms();
    return r_eglQueryDmaBufModifiersEXT ? r_eglQueryDmaBufModifiersEXT(md, format, max_mods, mods, external_only, num_mods) : EGL_FALSE;
}

static __eglMustCastToProperFunctionPointerType my_eglGetProcAddress(const char *proc)
{
    ensure_syms();
    if (proc) {
        if (strcmp(proc, "eglCreateImageKHR") == 0)
            return (__eglMustCastToProperFunctionPointerType)my_eglCreateImageKHR;
        if (strcmp(proc, "eglDestroyImageKHR") == 0)
            return (__eglMustCastToProperFunctionPointerType)my_eglDestroyImageKHR;
        if (strcmp(proc, "eglCreateImage") == 0)
            return (__eglMustCastToProperFunctionPointerType)my_eglCreateImage;
        if (strcmp(proc, "eglDestroyImage") == 0)
            return (__eglMustCastToProperFunctionPointerType)my_eglDestroyImage;
        if (strcmp(proc, "eglQueryDisplayAttribEXT") == 0)
            return (__eglMustCastToProperFunctionPointerType)my_eglQueryDisplayAttribEXT;
        if (strcmp(proc, "eglQueryDeviceStringEXT") == 0)
            return (__eglMustCastToProperFunctionPointerType)my_eglQueryDeviceStringEXT;
        if (strcmp(proc, "eglGetPlatformDisplayEXT") == 0)
            return (__eglMustCastToProperFunctionPointerType)my_eglGetPlatformDisplayEXT;
        if (strcmp(proc, "eglQueryDmaBufFormatsEXT") == 0)
            return (__eglMustCastToProperFunctionPointerType)my_eglQueryDmaBufFormatsEXT;
        if (strcmp(proc, "eglQueryDmaBufModifiersEXT") == 0)
            return (__eglMustCastToProperFunctionPointerType)my_eglQueryDmaBufModifiersEXT;
    }
    return r_eglGetProcAddress ? r_eglGetProcAddress(proc) : NULL;
}

#define EXPORT_EPOXY_PTR(name, target) \
    __attribute__((visibility("default"))) void *name = (void *)(target)

EXPORT_EPOXY_PTR(epoxy_eglInitialize, my_eglInitialize);
EXPORT_EPOXY_PTR(epoxy_eglTerminate, my_eglTerminate);
EXPORT_EPOXY_PTR(epoxy_eglBindAPI, my_eglBindAPI);
EXPORT_EPOXY_PTR(epoxy_eglChooseConfig, my_eglChooseConfig);
EXPORT_EPOXY_PTR(epoxy_eglCreateContext, my_eglCreateContext);
EXPORT_EPOXY_PTR(epoxy_eglMakeCurrent, my_eglMakeCurrent);
EXPORT_EPOXY_PTR(epoxy_eglDestroyContext, my_eglDestroyContext);
EXPORT_EPOXY_PTR(epoxy_eglQueryString, my_eglQueryString);
EXPORT_EPOXY_PTR(epoxy_eglGetError, my_eglGetError);
EXPORT_EPOXY_PTR(epoxy_eglGetCurrentDisplay, my_eglGetCurrentDisplay);
EXPORT_EPOXY_PTR(epoxy_eglGetPlatformDisplay, my_eglGetPlatformDisplay);
EXPORT_EPOXY_PTR(epoxy_eglGetPlatformDisplayEXT, my_eglGetPlatformDisplayEXT);
EXPORT_EPOXY_PTR(epoxy_eglGetProcAddress, my_eglGetProcAddress);
EXPORT_EPOXY_PTR(epoxy_eglQueryDisplayAttribEXT, my_eglQueryDisplayAttribEXT);
EXPORT_EPOXY_PTR(epoxy_eglQueryDeviceStringEXT, my_eglQueryDeviceStringEXT);
EXPORT_EPOXY_PTR(epoxy_eglCreateImageKHR, my_eglCreateImageKHR);
EXPORT_EPOXY_PTR(epoxy_eglDestroyImageKHR, my_eglDestroyImageKHR);
EXPORT_EPOXY_PTR(epoxy_eglCreateImage, my_eglCreateImage);
EXPORT_EPOXY_PTR(epoxy_eglDestroyImage, my_eglDestroyImage);
EXPORT_EPOXY_PTR(epoxy_eglQueryDmaBufFormatsEXT, my_eglQueryDmaBufFormatsEXT);
EXPORT_EPOXY_PTR(epoxy_eglQueryDmaBufModifiersEXT, my_eglQueryDmaBufModifiersEXT);
