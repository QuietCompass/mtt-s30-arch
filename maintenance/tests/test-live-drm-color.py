#!/usr/bin/env python3
"""Live MTT S30 DRM scanout color, format swizzle, Wayland EGL & Vulkan smoke gate.

Catches regressions such as:
  - KWin selecting XB24 primary CRTC scanout (whole-system red/blue channel swap)
  - AR24/XR24/AB24 R/B swizzle corruption
  - Broken libEGL_mtt_mesa_guard Wayland EGL initialization
  - Vulkan ICD / GLES hardware acceleration falling back to llvmpipe
  - Unhealthy mtgpu-ctl doctor / watchdog state
"""
import ctypes
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def run(cmd, env=None, check=True):
    return subprocess.run(cmd, env=env, text=True, capture_output=True, check=check)


def check_doctor():
    res = run(["mtgpu-ctl", "doctor"], check=False)
    out = res.stdout + res.stderr
    for key in ["ACTIVE=1", "DISPLAY_PRIMARY=1", "MODULE_LOADED=1",
                "UNCONFIRMED_BOOTS=0", "FORCED_FALLBACK=0"]:
        if key not in out:
            raise AssertionError(f"mtgpu-ctl doctor missing {key}:\n{out}")
    print("  PASS mtgpu-ctl doctor (ACTIVE=1, DISPLAY_PRIMARY=1, watchdog clean)")


def check_live_crtc_fourcc():
    lib = ctypes.CDLL("libdrm.so.2")
    fd = os.open("/dev/dri/card0", os.O_RDONLY)
    try:
        class DrmModeRes(ctypes.Structure):
            _fields_ = [
                ("count_fbs", ctypes.c_int), ("fbs", ctypes.POINTER(ctypes.c_uint32)),
                ("count_crtcs", ctypes.c_int), ("crtcs", ctypes.POINTER(ctypes.c_uint32)),
                ("count_connectors", ctypes.c_int), ("connectors", ctypes.POINTER(ctypes.c_uint32)),
                ("count_encoders", ctypes.c_int), ("encoders", ctypes.POINTER(ctypes.c_uint32)),
                ("min_width", ctypes.c_uint32), ("max_width", ctypes.c_uint32),
                ("min_height", ctypes.c_uint32), ("max_height", ctypes.c_uint32),
            ]
        class DrmModeCrtc(ctypes.Structure):
            _fields_ = [
                ("crtc_id", ctypes.c_uint32), ("buffer_id", ctypes.c_uint32),
                ("x", ctypes.c_uint32), ("y", ctypes.c_uint32),
                ("width", ctypes.c_uint32), ("height", ctypes.c_uint32),
                ("mode_valid", ctypes.c_int),
            ]
        class DrmModeFB2(ctypes.Structure):
            _fields_ = [
                ("fb_id", ctypes.c_uint32), ("width", ctypes.c_uint32), ("height", ctypes.c_uint32),
                ("pixel_format", ctypes.c_uint32), ("modifier", ctypes.c_uint64), ("flags", ctypes.c_uint32),
                ("handles", ctypes.c_uint32 * 4), ("pitches", ctypes.c_uint32 * 4), ("offsets", ctypes.c_uint32 * 4),
            ]
        lib.drmModeGetResources.restype = ctypes.POINTER(DrmModeRes)
        lib.drmModeGetCrtc.restype = ctypes.POINTER(DrmModeCrtc)
        lib.drmModeGetFB2.restype = ctypes.POINTER(DrmModeFB2)
        res = lib.drmModeGetResources(fd)
        assert res, "drmModeGetResources failed"
        found = 0
        for i in range(res.contents.count_crtcs):
            cid = res.contents.crtcs[i]
            crtc = lib.drmModeGetCrtc(fd, cid)
            if crtc and crtc.contents.buffer_id:
                fb = lib.drmModeGetFB2(fd, crtc.contents.buffer_id)
                assert fb, f"drmModeGetFB2 failed for CRTC {cid}"
                fourcc = fb.contents.pixel_format.to_bytes(4, "little").decode("ascii", "replace")
                found += 1
                if fourcc not in ("XR24", "AR24"):
                    raise AssertionError(
                        f"Active CRTC {cid} uses unsafe fourcc={fourcc!r} "
                        "(MTT S30 DISPC swaps R/B on XB24/AB24; expected XR24 or AR24)"
                    )
                print(f"  PASS Live CRTC {cid}: fb={fb.contents.fb_id} "
                      f"{fb.contents.width}x{fb.contents.height} fourcc={fourcc!r}")
        assert found > 0, "No active CRTC framebuffer found"
    finally:
        os.close(fd)


def check_egl_color_and_xb24_reject():
    c_src = r"""
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <assert.h>
#include <drm/drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void check_swizzle(EGLDisplay dpy, struct gbm_device *gbm,
                          uint32_t fmt, int expect_rb_swap_as_ar24, const char *name) {
    struct gbm_bo *bo = gbm_bo_create(gbm, 64, 64, fmt, GBM_BO_USE_RENDERING);
    assert(bo);
    int bfd = gbm_bo_get_fd(bo), stride = gbm_bo_get_stride(bo);
    PFNEGLCREATEIMAGEKHRPROC ci = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNEGLDESTROYIMAGEKHRPROC di = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC itt =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");

    EGLint a1[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_LINUX_DRM_FOURCC_EXT, (EGLint)fmt,
                    EGL_DMA_BUF_PLANE0_FD_EXT, bfd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                    EGL_DMA_BUF_PLANE0_PITCH_EXT, stride, EGL_NONE };
    EGLImageKHR img1 = ci(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a1);
    assert(img1 != EGL_NO_IMAGE_KHR);
    GLuint t1 = 0, f1 = 0;
    glGenTextures(1, &t1); glBindTexture(GL_TEXTURE_2D, t1); itt(GL_TEXTURE_2D, img1);
    glGenFramebuffers(1, &f1); glBindFramebuffer(GL_FRAMEBUFFER, f1);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t1, 0);
    glClearColor(1.0f, 64.0f/255.0f, 16.0f/255.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    uint8_t s[4] = {0};
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, s);
    assert(abs((int)s[0] - 255) <= 2 && abs((int)s[1] - 64) <= 2 && abs((int)s[2] - 16) <= 2);

    EGLint a2[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_ARGB8888,
                    EGL_DMA_BUF_PLANE0_FD_EXT, bfd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                    EGL_DMA_BUF_PLANE0_PITCH_EXT, stride, EGL_NONE };
    EGLImageKHR img2 = ci(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a2);
    assert(img2 != EGL_NO_IMAGE_KHR);
    GLuint t2 = 0, f2 = 0;
    glGenTextures(1, &t2); glBindTexture(GL_TEXTURE_2D, t2); itt(GL_TEXTURE_2D, img2);
    glGenFramebuffers(1, &f2); glBindFramebuffer(GL_FRAMEBUFFER, f2);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t2, 0);
    uint8_t r[4] = {0};
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, r);
    if (expect_rb_swap_as_ar24) {
        assert(abs((int)r[0] - 16) <= 2 && abs((int)r[1] - 64) <= 2 && abs((int)r[2] - 255) <= 2);
    } else {
        assert(abs((int)r[0] - 255) <= 2 && abs((int)r[1] - 64) <= 2 && abs((int)r[2] - 16) <= 2);
    }
    glDeleteFramebuffers(1, &f2); glDeleteTextures(1, &t2); di(dpy, img2);
    glDeleteFramebuffers(1, &f1); glDeleteTextures(1, &t1); di(dpy, img1);
    close(bfd); gbm_bo_destroy(bo);
    printf("  PASS DMA-BUF color order %s: self=(%u,%u,%u) as_AR24=(%u,%u,%u)\n",
           name, s[0], s[1], s[2], r[0], r[1], r[2]);
}

int main(void) {
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    assert(fd >= 0);
    struct gbm_device *gbm = gbm_create_device(fd);
    assert(gbm);
    PFNEGLGETPLATFORMDISPLAYEXTPROC gp =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gp(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    assert(eglInitialize(dpy, NULL, NULL));
    EGLint ca[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE };
    EGLConfig cfg; EGLint n = 0;
    assert(eglChooseConfig(dpy, ca, &cfg, 1, &n) && n >= 1);
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    assert(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    const char *ren = (const char *)glGetString(GL_RENDERER);
    assert(ren && strstr(ren, "MTT S30"));

    check_swizzle(dpy, gbm, DRM_FORMAT_ARGB8888, 0, "AR24");
    check_swizzle(dpy, gbm, DRM_FORMAT_XRGB8888, 0, "XR24");
    check_swizzle(dpy, gbm, DRM_FORMAT_ABGR8888, 1, "AB24");

    /* XB24 MUST remain unimportable so KWin never picks XB24 for DISPC primary scanout */
    struct gbm_bo *xbo = gbm_bo_create(gbm, 64, 64, DRM_FORMAT_XBGR8888, GBM_BO_USE_RENDERING);
    assert(xbo);
    int xfd = gbm_bo_get_fd(xbo), xstride = gbm_bo_get_stride(xbo);
    PFNEGLCREATEIMAGEKHRPROC ci = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    EGLint xa_img[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_XBGR8888,
                        EGL_DMA_BUF_PLANE0_FD_EXT, xfd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                        EGL_DMA_BUF_PLANE0_PITCH_EXT, xstride, EGL_NONE };
    EGLImageKHR ximg = ci(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, xa_img);
    assert(ximg == EGL_NO_IMAGE_KHR);
    printf("  PASS XB24 rejected cleanly (prevents KWin DISPC R/B swap)\n");
    close(xfd); gbm_bo_destroy(xbo);
    eglTerminate(dpy); gbm_device_destroy(gbm); close(fd);
    return 0;
}
"""
    with tempfile.TemporaryDirectory(prefix="mtgpu-color-") as td:
        src = Path(td) / "t.c"
        exe = Path(td) / "t"
        src.write_text(c_src)
        run(["gcc", "-O2", str(src), "-o", str(exe), "-lEGL", "-lGLESv2", "-lgbm"])
        res = run([str(exe)])
        print(res.stdout.strip())


def check_wayland_mesa_guard():
    if not os.environ.get("WAYLAND_DISPLAY"):
        print("  SKIP Wayland mesa guard check (no WAYLAND_DISPLAY)")
        return
    c_src = r"""
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <wayland-client.h>
int main(void) {
    struct wl_display *wld = wl_display_connect(NULL);
    assert(wld);
    PFNEGLGETPLATFORMDISPLAYEXTPROC gp =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gp(EGL_PLATFORM_WAYLAND_KHR, wld, NULL);
    EGLint maj = 0, min = 0;
    assert(dpy != EGL_NO_DISPLAY && eglInitialize(dpy, &maj, &min));
    EGLint ca[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE };
    EGLConfig cfg; EGLint n = 0;
    assert(eglChooseConfig(dpy, ca, &cfg, 1, &n) && n >= 1);
    assert(eglBindAPI(EGL_OPENGL_ES_API));
    EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    assert(ctx != EGL_NO_CONTEXT);
    assert(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    const char *ren = (const char *)glGetString(GL_RENDERER);
    assert(ren && strstr(ren, "MTT S30"));
    printf("  PASS Wayland EGL init (%d.%d vendor=%s renderer=%s)\n",
           maj, min, eglQueryString(dpy, EGL_VENDOR), ren);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    eglTerminate(dpy);
    wl_display_disconnect(wld);
    return 0;
}
"""
    with tempfile.TemporaryDirectory(prefix="mtgpu-wl-") as td:
        src = Path(td) / "wl.c"
        exe = Path(td) / "wl"
        src.write_text(c_src)
        run(["gcc", "-O2", str(src), "-o", str(exe), "-lEGL", "-lGLESv2", "-lwayland-client"])
        res = run([str(exe)])
        print(res.stdout.strip())


def check_vulkan():
    if not subprocess.run(["which", "vulkaninfo"], capture_output=True).returncode == 0:
        print("  SKIP vulkaninfo (not installed)")
        return
    res = run(["vulkaninfo", "--summary"], check=False)
    out = res.stdout + res.stderr
    if res.returncode != 0 or "MTT S30" not in out:
        raise AssertionError(f"vulkaninfo failed or MTT S30 missing (rc={res.returncode}):\n{out[:800]}")
    wsi_errors = [l for l in out.splitlines() if "ERROR_SURFACE_" in l or "VK_ERROR_" in l]
    if wsi_errors:
        raise AssertionError("vulkaninfo reported Vulkan/WSI surface errors:\n" + "\n".join(wsi_errors[:10]))
    print("  PASS vulkaninfo --summary enumerates MTT S30 (0 WSI surface errors)")


def main():
    check_doctor()
    check_live_crtc_fourcc()
    check_egl_color_and_xb24_reject()
    check_wayland_mesa_guard()
    check_vulkan()


if __name__ == "__main__":
    main()
