/* SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>
#include <glvnd/libeglabi.h>
#include "mtgpu_guard_common.h"

#ifndef GUARD_TARGET_PATH
#define GUARD_TARGET_PATH "/usr/lib/libEGL_mtgpu.so.0"
#endif

typedef const char *(EGLAPIENTRY *PFN_eglQueryString)(EGLDisplay dpy, EGLint name);

struct ext_cache_entry {
    const char *orig_ptr;
    char *orig_copy;
    char *filtered;
    struct ext_cache_entry *next;
};

static pthread_mutex_t g_egl_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_target_handle = NULL;
static __PFNEGLMAINPROC g_real_egl_main = NULL;
static void *(*g_real_get_proc)(const char *procName) = NULL;
static PFN_eglQueryString g_real_query_string = NULL;
static struct ext_cache_entry *g_ext_cache = NULL;

/*
 * On MTT S30 (sync_mode >= 2 / MTSem semaphore mode), libGLESv2_MUSA_MESA.so
 * hardcodes native fence fd export to -1 while the vendor EGL libraries still
 * advertise EGL_ANDROID_native_fence_sync. Chromium/Electron treat a -1 return
 * from eglDupNativeFenceFDANDROID() as fatal (SIGTRAP). Filter that exact
 * extension token out so clients cleanly use EGL_KHR_fence_sync instead.
 */
static const char *strip_broken_ext(const char *exts)
{
    static const char needle[] = "EGL_ANDROID_native_fence_sync";
    const size_t nlen = sizeof(needle) - 1;
    const char *p;
    int found = 0;
    struct ext_cache_entry *e;
    char *out;
    char *orig_copy;
    size_t len, out_len = 0;

    if (!exts)
        return NULL;

    p = exts;
    while ((p = strstr(p, needle)) != NULL) {
        int left_ok = (p == exts || p[-1] == ' ');
        int right_ok = (p[nlen] == '\0' || p[nlen] == ' ');
        if (left_ok && right_ok) {
            found = 1;
            break;
        }
        p += nlen;
    }
    if (!found)
        return exts;

    pthread_mutex_lock(&g_egl_lock);
    for (e = g_ext_cache; e; e = e->next) {
        if (e->orig_ptr == exts && strcmp(e->orig_copy, exts) == 0) {
            const char *res = e->filtered;
            pthread_mutex_unlock(&g_egl_lock);
            return res;
        }
    }

    len = strlen(exts);
    out = malloc(len + 1);
    orig_copy = strdup(exts);
    e = calloc(1, sizeof(*e));
    if (!out || !orig_copy || !e) {
        free(out);
        free(orig_copy);
        free(e);
        pthread_mutex_unlock(&g_egl_lock);
        return exts;
    }

    p = exts;
    while (*p) {
        const char *tok_start;
        size_t tok_len;
        while (*p == ' ')
            p++;
        if (!*p)
            break;
        tok_start = p;
        while (*p && *p != ' ')
            p++;
        tok_len = (size_t)(p - tok_start);
        if (tok_len == nlen && memcmp(tok_start, needle, nlen) == 0)
            continue;
        if (out_len)
            out[out_len++] = ' ';
        memcpy(out + out_len, tok_start, tok_len);
        out_len += tok_len;
    }
    out[out_len] = '\0';

    e->orig_ptr = exts;
    e->orig_copy = orig_copy;
    e->filtered = out;
    e->next = g_ext_cache;
    g_ext_cache = e;
    pthread_mutex_unlock(&g_egl_lock);
    return out;
}

static const char *EGLAPIENTRY guarded_eglQueryString(EGLDisplay dpy, EGLint name)
{
    PFN_eglQueryString real_qs;
    const char *res;

    pthread_mutex_lock(&g_egl_lock);
    real_qs = g_real_query_string;
    pthread_mutex_unlock(&g_egl_lock);

    if (!real_qs)
        return NULL;

    res = real_qs(dpy, name);
    if (name == EGL_EXTENSIONS)
        return strip_broken_ext(res);
    return res;
}

static void *guarded_get_proc_address(const char *procName)
{
    void *(*real_get_proc)(const char *);
    PFN_eglQueryString real_qs;

    pthread_mutex_lock(&g_egl_lock);
    real_get_proc = g_real_get_proc;
    real_qs = g_real_query_string;
    pthread_mutex_unlock(&g_egl_lock);

    if (!real_get_proc)
        return NULL;

    if (procName && strcmp(procName, "eglQueryString") == 0) {
        if (!real_qs) {
            real_qs = (PFN_eglQueryString)real_get_proc(procName);
            pthread_mutex_lock(&g_egl_lock);
            if (!g_real_query_string)
                g_real_query_string = real_qs;
            else
                real_qs = g_real_query_string;
            pthread_mutex_unlock(&g_egl_lock);
        }
        return real_qs ? (void *)guarded_eglQueryString : NULL;
    }

    return real_get_proc(procName);
}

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
        pthread_mutex_lock(&g_egl_lock);
        if (!g_real_get_proc)
            g_real_get_proc = imports->getProcAddress;
        if (!g_real_query_string)
            g_real_query_string = (PFN_eglQueryString)g_real_get_proc("eglQueryString");
        pthread_mutex_unlock(&g_egl_lock);
        imports->getProcAddress = guarded_get_proc_address;
    }
    return ok;
}
