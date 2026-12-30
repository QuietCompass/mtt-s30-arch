/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <libdrm/drm_fourcc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_drmcommon.h>

/**
 * Clean VA-API dispatcher wrapper replacing upstream mtgpu_drv_video.so.
 *
 * Selects mtgpu_drv_video_1.so or mtgpu_drv_video_2.so based on
 * /sys/module/mtgpu/parameters/mtgpu_drm_major, and intercepts both
 * vaCreateSurfaces2 and vaCreateImage to remap VA_FOURCC_BGRX / RGBX / XRGB /
 * XBGR (and corresponding DRM formats) to their alpha-bearing counterparts so
 * mtgpu_drv_video_2.so VPP and CPU upload paths avoid unsupported M3dFormat 47
 * and output accurate YUV/RGB color channels.
 */

typedef VAStatus (*va_create_surfaces2_fn)(
    VADriverContextP ctx,
    unsigned int format,
    unsigned int width,
    unsigned int height,
    VASurfaceID *surfaces,
    unsigned int num_surfaces,
    VASurfaceAttrib *attrib_list,
    unsigned int num_attribs);

typedef VAStatus (*va_create_image_fn)(
    VADriverContextP ctx,
    VAImageFormat *format,
    int width,
    int height,
    VAImage *image);

static pthread_mutex_t g_va_lock = PTHREAD_MUTEX_INITIALIZER;
static va_create_surfaces2_fn g_orig_create_surfaces2 = NULL;
static va_create_image_fn g_orig_create_image = NULL;

static int fix_xrgb_enabled(void)
{
    const char *env = getenv("MTGPU_VA_FIX_XRGB");
    return !env || env[0] != '0';
}

static uint32_t remap_va_fourcc(uint32_t fourcc)
{
    switch (fourcc) {
    case VA_FOURCC_BGRX:
        return VA_FOURCC_BGRA;
    case VA_FOURCC_RGBX:
        return VA_FOURCC_RGBA;
    case VA_FOURCC_XRGB:
        return VA_FOURCC_ARGB;
    case VA_FOURCC_XBGR:
        return VA_FOURCC_ABGR;
    default:
        return fourcc;
    }
}

static uint32_t remap_drm_fourcc(uint32_t fourcc)
{
    switch (fourcc) {
    case DRM_FORMAT_XRGB8888:
        return DRM_FORMAT_ARGB8888;
    case DRM_FORMAT_XBGR8888:
        return DRM_FORMAT_ABGR8888;
    case DRM_FORMAT_RGBX8888:
        return DRM_FORMAT_RGBA8888;
    case DRM_FORMAT_BGRX8888:
        return DRM_FORMAT_BGRA8888;
    default:
        return fourcc;
    }
}

static VAStatus wrap_vaCreateImage(
    VADriverContextP ctx,
    VAImageFormat *format,
    int width,
    int height,
    VAImage *image)
{
    va_create_image_fn orig_fn;
    VAImageFormat remapped;
    uint32_t mapped_fourcc;
    VAStatus st;

    pthread_mutex_lock(&g_va_lock);
    orig_fn = g_orig_create_image;
    pthread_mutex_unlock(&g_va_lock);

    if (!orig_fn)
        return VA_STATUS_ERROR_UNKNOWN;

    if (!fix_xrgb_enabled() || !format)
        return orig_fn(ctx, format, width, height, image);

    mapped_fourcc = remap_va_fourcc(format->fourcc);
    if (mapped_fourcc == format->fourcc)
        return orig_fn(ctx, format, width, height, image);

    remapped = *format;
    remapped.fourcc = mapped_fourcc;
    if (remapped.bits_per_pixel == 32) {
        remapped.depth = 32;
        if (remapped.alpha_mask == 0)
            remapped.alpha_mask = ~(remapped.red_mask | remapped.green_mask | remapped.blue_mask);
    }

    st = orig_fn(ctx, &remapped, width, height, image);
    if (st == VA_STATUS_SUCCESS && image)
        image->format = *format;
    return st;
}

static VAStatus wrap_vaCreateSurfaces2(
    VADriverContextP ctx,
    unsigned int format,
    unsigned int width,
    unsigned int height,
    VASurfaceID *surfaces,
    unsigned int num_surfaces,
    VASurfaceAttrib *attrib_list,
    unsigned int num_attribs)
{
    va_create_surfaces2_fn orig_fn;
    VASurfaceAttrib stack_attrs[32];
    VASurfaceAttrib *attrs = NULL;
    VADRMPRIMESurfaceDescriptor stack_prime2;
    VADRMPRIMESurfaceDescriptor *prime2_heap = NULL;
    VADRMPRIME3SurfaceDescriptor stack_prime3;
    VADRMPRIME3SurfaceDescriptor *prime3_heap = NULL;
    VASurfaceAttribExternalBuffers stack_ext;
    VASurfaceAttribExternalBuffers *ext_heap = NULL;
    int mem_type = 0;
    int ext_idx = -1;
    unsigned int i;
    VAStatus st;

    pthread_mutex_lock(&g_va_lock);
    orig_fn = g_orig_create_surfaces2;
    pthread_mutex_unlock(&g_va_lock);

    if (!orig_fn)
        return VA_STATUS_ERROR_UNKNOWN;

    if (!fix_xrgb_enabled() || !attrib_list || num_attribs == 0 || num_surfaces == 0)
        return orig_fn(ctx, format, width, height, surfaces, num_surfaces, attrib_list, num_attribs);

    if (num_attribs <= 32) {
        attrs = stack_attrs;
    } else {
        attrs = calloc(num_attribs, sizeof(VASurfaceAttrib));
        if (!attrs)
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    memcpy(attrs, attrib_list, num_attribs * sizeof(VASurfaceAttrib));

    for (i = 0; i < num_attribs; ++i) {
        if (attrs[i].type == VASurfaceAttribMemoryType &&
            attrs[i].value.type == VAGenericValueTypeInteger) {
            mem_type = attrs[i].value.value.i;
        } else if (attrs[i].type == VASurfaceAttribPixelFormat &&
                   attrs[i].value.type == VAGenericValueTypeInteger) {
            attrs[i].value.value.i = (int)remap_va_fourcc((uint32_t)attrs[i].value.value.i);
        } else if (attrs[i].type == VASurfaceAttribExternalBufferDescriptor &&
                   attrs[i].value.type == VAGenericValueTypePointer &&
                   attrs[i].value.value.p != NULL) {
            ext_idx = (int)i;
        }
    }

    if (ext_idx >= 0) {
        if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
            const VADRMPRIMESurfaceDescriptor *src =
                (const VADRMPRIMESurfaceDescriptor *)attrs[ext_idx].value.value.p;
            VADRMPRIMESurfaceDescriptor *dst =
                (num_surfaces == 1) ? &stack_prime2 : (prime2_heap = calloc(num_surfaces, sizeof(*dst)));
            if (!dst) {
                if (attrs != stack_attrs)
                    free(attrs);
                return VA_STATUS_ERROR_ALLOCATION_FAILED;
            }
            for (unsigned int s = 0; s < num_surfaces; ++s) {
                dst[s] = src[s];
                dst[s].fourcc = remap_va_fourcc(dst[s].fourcc);
                for (uint32_t l = 0; l < dst[s].num_layers && l < 4; ++l)
                    dst[s].layers[l].drm_format = remap_drm_fourcc(dst[s].layers[l].drm_format);
            }
            attrs[ext_idx].value.value.p = dst;
        } else if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3) {
            const VADRMPRIME3SurfaceDescriptor *src =
                (const VADRMPRIME3SurfaceDescriptor *)attrs[ext_idx].value.value.p;
            VADRMPRIME3SurfaceDescriptor *dst =
                (num_surfaces == 1) ? &stack_prime3 : (prime3_heap = calloc(num_surfaces, sizeof(*dst)));
            if (!dst) {
                if (attrs != stack_attrs)
                    free(attrs);
                return VA_STATUS_ERROR_ALLOCATION_FAILED;
            }
            for (unsigned int s = 0; s < num_surfaces; ++s) {
                dst[s] = src[s];
                dst[s].fourcc = remap_va_fourcc(dst[s].fourcc);
                for (uint32_t l = 0; l < dst[s].num_layers && l < 4; ++l)
                    dst[s].layers[l].drm_format = remap_drm_fourcc(dst[s].layers[l].drm_format);
            }
            attrs[ext_idx].value.value.p = dst;
        } else if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) {
            const VASurfaceAttribExternalBuffers *src =
                (const VASurfaceAttribExternalBuffers *)attrs[ext_idx].value.value.p;
            VASurfaceAttribExternalBuffers *dst =
                (num_surfaces == 1) ? &stack_ext : (ext_heap = calloc(num_surfaces, sizeof(*dst)));
            if (!dst) {
                if (attrs != stack_attrs)
                    free(attrs);
                return VA_STATUS_ERROR_ALLOCATION_FAILED;
            }
            for (unsigned int s = 0; s < num_surfaces; ++s) {
                dst[s] = src[s];
                dst[s].pixel_format = remap_va_fourcc(dst[s].pixel_format);
            }
            attrs[ext_idx].value.value.p = dst;
        }
    }

    st = orig_fn(ctx, format, width, height, surfaces, num_surfaces, attrs, num_attribs);

    free(prime2_heap);
    free(prime3_heap);
    free(ext_heap);
    if (attrs != stack_attrs)
        free(attrs);
    return st;
}

static VAStatus load_and_init(VADriverContextP ctx, const char *sym_name)
{
    Dl_info info;
    char path[512] = {0};
    char *slash;
    const char *soname = "mtgpu_drv_video_1.so";
    FILE *fp;
    void *handle;
    VAStatus (*real_init)(VADriverContextP);
    VAStatus st;

    fp = fopen("/sys/module/mtgpu/parameters/mtgpu_drm_major", "r");
    if (fp) {
        char ch = 0;
        if (fread(&ch, 1, 1, fp) == 1 && ch == '2')
            soname = "mtgpu_drv_video_2.so";
        fclose(fp);
    }

    if (!dladdr((void *)load_and_init, &info) || !info.dli_fname ||
        strlen(info.dli_fname) + strlen(soname) + 2 > sizeof(path)) {
        snprintf(path, sizeof(path), "/usr/lib/dri/%s", soname);
    } else {
        snprintf(path, sizeof(path), "%s", info.dli_fname);
        slash = strrchr(path, '/');
        if (slash)
            snprintf(slash + 1, sizeof(path) - (size_t)(slash + 1 - path), "%s", soname);
        else
            snprintf(path, sizeof(path), "/usr/lib/dri/%s", soname);
    }

    handle = dlopen(path, RTLD_NOW | RTLD_GLOBAL | RTLD_NODELETE);
    if (!handle) {
        fprintf(stderr, "Error: failed to open %s.\n", path);
        return VA_STATUS_ERROR_UNKNOWN;
    }

    real_init = (VAStatus (*)(VADriverContextP))dlsym(handle, sym_name);
    if (!real_init) {
        fprintf(stderr, "Error: failed to load %s.\n", sym_name);
        dlclose(handle);
        return VA_STATUS_ERROR_UNKNOWN;
    }

    st = real_init(ctx);
    dlclose(handle);

    if (st == VA_STATUS_SUCCESS && ctx && ctx->vtable) {
        pthread_mutex_lock(&g_va_lock);
        if (ctx->vtable->vaCreateSurfaces2 &&
            ctx->vtable->vaCreateSurfaces2 != wrap_vaCreateSurfaces2) {
            if (!g_orig_create_surfaces2)
                g_orig_create_surfaces2 = ctx->vtable->vaCreateSurfaces2;
            if (ctx->vtable->vaCreateSurfaces2 == g_orig_create_surfaces2)
                ctx->vtable->vaCreateSurfaces2 = wrap_vaCreateSurfaces2;
        }
        if (ctx->vtable->vaCreateImage &&
            ctx->vtable->vaCreateImage != wrap_vaCreateImage) {
            if (!g_orig_create_image)
                g_orig_create_image = ctx->vtable->vaCreateImage;
            if (ctx->vtable->vaCreateImage == g_orig_create_image)
                ctx->vtable->vaCreateImage = wrap_vaCreateImage;
        }
        pthread_mutex_unlock(&g_va_lock);
    }
    return st;
}

#define DEFINE_VA_INIT(maj, min) \
    __attribute__((visibility("default"))) \
    VAStatus __vaDriverInit_##maj##_##min(VADriverContextP ctx) \
    { \
        return load_and_init(ctx, "__vaDriverInit_" #maj "_" #min); \
    }

DEFINE_VA_INIT(1, 4)
DEFINE_VA_INIT(1, 5)
DEFINE_VA_INIT(1, 7)
DEFINE_VA_INIT(1, 12)
DEFINE_VA_INIT(1, 18)
DEFINE_VA_INIT(1, 20)
