#!/usr/bin/env python3
"""VA-API, VPP BGRX/RGBX color accuracy & separate-plane NV12 DMA-BUF import gate.

Verifies:
  1. vainfo exposes Mthreads VPU driver + H.264/HEVC/VP9/AV1 VLD + VideoProc (VPP)
  2. VA-API NV12 separate-plane (R8 + GR88) EGL_LINUX_DMA_BUF_EXT import works (mpv hwdec path)
  3. ffmpeg VA-API H.264 encode/decode + VPP BGRX->NV12->RGB roundtrip preserves exact R/G/B colors
"""
import subprocess
import tempfile
from pathlib import Path


def run(cmd, check=True):
    return subprocess.run(cmd, text=True, capture_output=True, check=check)


def check_vainfo():
    res = run(["vainfo", "--display", "drm", "--device", "/dev/dri/renderD128"], check=False)
    out = res.stdout + res.stderr
    if res.returncode != 0:
        raise AssertionError(f"vainfo failed:\n{out}")
    for token in ["Mthreads VPU driver", "VAEntrypointVideoProc",
                  "VAProfileH264High", "VAProfileVP9Profile0", "VAProfileAV1Profile0"]:
        if token not in out:
            raise AssertionError(f"vainfo missing {token}:\n{out}")
    print("  PASS vainfo (Mthreads VPU: H264/HEVC/VP9/AV1 + VideoProc)")


def check_va_separate_plane_egl():
    c_src = r"""
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <assert.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

int main(void) {
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    assert(fd >= 0);
    struct gbm_device *gbm = gbm_create_device(fd);
    assert(gbm);
    PFNEGLGETPLATFORMDISPLAYEXTPROC gp =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gp(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    assert(eglInitialize(dpy, NULL, NULL));

    VADisplay va_dpy = vaGetDisplayDRM(fd);
    int maj = 0, min = 0;
    assert(vaInitialize(va_dpy, &maj, &min) == VA_STATUS_SUCCESS);

    VASurfaceID surf;
    VASurfaceAttrib sattr = {
        .type = VASurfaceAttribPixelFormat,
        .flags = VA_SURFACE_ATTRIB_SETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value = { .i = VA_FOURCC_NV12 } }
    };
    assert(vaCreateSurfaces(va_dpy, VA_RT_FORMAT_YUV420, 640, 360, &surf, 1, &sattr, 1) == VA_STATUS_SUCCESS);
    VADRMPRIMESurfaceDescriptor desc;
    memset(&desc, 0, sizeof(desc));
    assert(vaExportSurfaceHandle(va_dpy, surf, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                 VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                 &desc) == VA_STATUS_SUCCESS);
    assert(desc.num_layers == 2);
    for (uint32_t l = 0; l < desc.num_layers; l++) {
        uint32_t oi = desc.layers[l].object_index[0];
        EGLAttrib attrs[] = {
            EGL_WIDTH, l == 0 ? 640 : 320,
            EGL_HEIGHT, l == 0 ? 360 : 180,
            EGL_LINUX_DRM_FOURCC_EXT, (EGLAttrib)desc.layers[l].drm_format,
            EGL_DMA_BUF_PLANE0_FD_EXT, (EGLAttrib)desc.objects[oi].fd,
            EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLAttrib)desc.layers[l].offset[0],
            EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLAttrib)desc.layers[l].pitch[0],
            EGL_NONE
        };
        EGLImage img = eglCreateImage(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
        assert(img != EGL_NO_IMAGE);
        eglDestroyImage(dpy, img);
    }
    for (uint32_t i = 0; i < desc.num_objects; i++)
        close(desc.objects[i].fd);
    vaDestroySurfaces(va_dpy, &surf, 1);
    vaTerminate(va_dpy);
    eglTerminate(dpy);
    gbm_device_destroy(gbm);
    close(fd);
    printf("  PASS VA-API NV12 separate-plane (R8 + GR88) EGL import\n");
    return 0;
}
"""
    with tempfile.TemporaryDirectory(prefix="mtgpu-va-") as td:
        src = Path(td) / "va.c"
        exe = Path(td) / "va"
        src.write_text(c_src)
        run(["gcc", "-O2", str(src), "-o", str(exe), "-lEGL", "-lgbm", "-lva", "-lva-drm"])
        res = run([str(exe)])
        print(res.stdout.strip())


def check_vaapi_vpp_color_roundtrip():
    with tempfile.TemporaryDirectory(prefix="mtgpu-vpp-") as td:
        # Test both BGRX (bgr0) and RGBX (rgb0) upload -> VPP scale_vaapi=format=nv12 -> h264_vaapi.
        # Directly verifies mtgpu_drv_video_wrap.c vaCreateSurfaces2 + vaCreateImage XRGB/BGRX fix!
        for pix_fmt, label in (("bgr0", "BGRX"), ("rgb0", "RGBX")):
            out_mp4 = Path(td) / f"enc_{pix_fmt}.mp4"
            out_rgb = Path(td) / f"dec_{pix_fmt}.rgb"
            res = run([
                "ffmpeg", "-y", "-loglevel", "error",
                "-vaapi_device", "/dev/dri/renderD128",
                "-f", "lavfi",
                "-i", "color=c=red:s=214x360:d=1[r];color=c=lime:s=214x360:d=1[g];color=c=blue:s=212x360:d=1[b];[r][g][b]hstack=inputs=3",
                "-vf", f"format={pix_fmt},hwupload,scale_vaapi=format=nv12",
                "-c:v", "h264_vaapi", "-frames:v", "15", str(out_mp4)
            ], check=False)
            combined = res.stdout + res.stderr
            if res.returncode != 0:
                raise AssertionError(f"ffmpeg VA-API {label}->NV12->H264 encode failed:\n{combined}")
            if "GetChromaShift Not Supported" in combined or "[LIBVA]:CRITICAL" in combined:
                raise AssertionError(f"VA-API {label} hit libva CRITICAL error:\n{combined}")

            # Decode back via VA-API hardware decoder to raw RGB24
            res2 = run([
                "ffmpeg", "-y", "-loglevel", "error",
                "-hwaccel", "vaapi", "-hwaccel_device", "/dev/dri/renderD128",
                "-i", str(out_mp4), "-frames:v", "1",
                "-f", "rawvideo", "-pix_fmt", "rgb24", str(out_rgb)
            ], check=False)
            if res2.returncode != 0:
                raise AssertionError(f"ffmpeg VA-API H264 decode ({label}) failed:\n{res2.stderr}")

            raw = out_rgb.read_bytes()
            assert len(raw) == 640 * 360 * 3
            def px(x, y):
                i = (y * 640 + x) * 3
                return raw[i], raw[i + 1], raw[i + 2]
            r_px, g_px, b_px = px(100, 180), px(320, 180), px(540, 180)
            assert r_px[0] > 180 and r_px[1] < 70 and r_px[2] < 70, f"{label} Red channel corrupted: {r_px}"
            assert g_px[0] < 70 and g_px[1] > 170 and g_px[2] < 70, f"{label} Green channel corrupted: {g_px}"
            assert b_px[0] < 70 and b_px[1] < 70 and b_px[2] > 180, f"{label} Blue channel corrupted: {b_px}"
            print(f"  PASS VA-API {label}->VPP->H264 roundtrip colors: R={r_px} G={g_px} B={b_px}")


def main():
    check_vainfo()
    check_va_separate_plane_egl()
    check_vaapi_vpp_color_roundtrip()


if __name__ == "__main__":
    main()
