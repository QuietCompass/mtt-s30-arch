/* SPDX-License-Identifier: MIT */
/* CPU-only. Import synthetic native fences and exercise both public hook paths. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

enum { ORIGINAL = 71, COPY = 72 };
enum scenario {
    READY, PENDING, DUP_ERROR, POLL_ERROR, INVALID, HANGUP, MIXED,
    SYSCALL_ERROR, FENCE_ERROR, INFO_ERROR, INTERRUPTED, LONG_WAIT
};
static const char *const names[] = {
    "ready", "pending", "dup failure", "POLLERR", "POLLNVAL", "POLLHUP",
    "POLLIN|POLLERR", "poll failure", "failed fence", "ioctl failure"
};
static enum scenario scenario;
static int imported, copied, polls, delegates, failures;
static uint64_t elapsed_ms;

static inline int fake_clock(clockid_t id, struct timespec *t)
{
    assert(id == CLOCK_MONOTONIC);
    t->tv_sec = elapsed_ms / 1000;
    t->tv_nsec = (elapsed_ms % 1000) * 1000000;
    return 0;
}

static int fake_fcntl(int fd, int cmd, ...)
{
    assert(fd == ORIGINAL && imported && !copied && cmd == F_DUPFD_CLOEXEC);
    if (scenario == DUP_ERROR) {
        errno = EMFILE;
        return -1;
    }
    copied = 1;
    return COPY;
}

static int fake_close(int fd)
{
    assert(imported);
    if (fd == ORIGINAL) {
        assert(!copied);
        imported = 0;
    } else {
        assert(fd == COPY && copied);
        copied = 0;
    }
    return 0;
}

static int fake_poll(struct pollfd *p, nfds_t n, int ms)
{
    assert(copied && n == 1 && p->fd == COPY && p->events == POLLIN);
    ++polls;
    if (scenario == INTERRUPTED) {
        if (polls == 1) {
            assert(ms == 10);
            elapsed_ms += 7;
            errno = EINTR;
            return -1;
        }
        assert(polls == 2 && ms == 3);
        return 0;
    }
    if (scenario == LONG_WAIT) {
        assert(polls <= 2 && ms == (polls == 1 ? INT_MAX : 1));
        elapsed_ms += ms;
        return 0;
    }
    assert(ms == (polls == 1 ? 1 : polls == 2 ? 5000 : 0));
    switch (scenario) {
    case PENDING:       return 0;
    case SYSCALL_ERROR: errno = EIO; return -1;
    case POLL_ERROR:    p->revents = POLLERR; break;
    case INVALID:       p->revents = POLLNVAL; break;
    case HANGUP:        p->revents = POLLHUP; break;
    case MIXED:         p->revents = POLLIN | POLLERR; break;
    default:            p->revents = POLLIN; break;
    }
    return 1;
}

static int fake_ioctl(int fd, unsigned long request, void *arg)
{
    assert(copied && fd == COPY && request == SYNC_IOC_FILE_INFO);
    if (scenario == INFO_ERROR) {
        errno = EIO;
        return -1;
    }
    struct sync_file_info *info = arg;
    info->status = scenario == FENCE_ERROR ? -EIO : scenario == PENDING ? 0 : 1;
    return 0;
}

#define fcntl fake_fcntl
#define close fake_close
#define poll fake_poll
#define ioctl fake_ioctl
#define clock_gettime fake_clock
#include "egl_guard.c"
#undef clock_gettime
#undef ioctl
#undef poll
#undef close
#undef fcntl

/* Delegation must be limited to handles belonging to the real EGL provider. */
static char external;
static EGLint EGLAPIENTRY vendor_client(EGLDisplay dpy, EGLSync s, EGLint flags, EGLTime timeout)
{
    assert(!dpy && s == &external && !flags && timeout == 17);
    ++delegates;
    return EGL_TIMEOUT_EXPIRED_KHR;
}

static EGLBoolean EGLAPIENTRY vendor_server(EGLDisplay dpy, EGLSync s, EGLint flags)
{
    assert(!dpy && s == &external && !flags);
    ++delegates;
    return EGL_TRUE;
}

static EGLint EGLAPIENTRY vendor_server_khr(EGLDisplay dpy, EGLSyncKHR s, EGLint flags)
{
    return vendor_server(dpy, s, flags);
}

static EGLBoolean EGLAPIENTRY vendor_attrib(EGLDisplay dpy, EGLSync s, EGLint attr, EGLAttrib *out)
{
    assert(!dpy && s == &external && attr == EGL_SYNC_STATUS_KHR);
    ++delegates;
    *out = EGL_UNSIGNALED_KHR;
    return EGL_TRUE;
}

static EGLBoolean EGLAPIENTRY vendor_attrib_khr(EGLDisplay dpy, EGLSyncKHR s, EGLint attr, EGLint *out)
{
    EGLAttrib v;
    EGLBoolean ok = vendor_attrib(dpy, s, attr, &v);
    *out = v;
    return ok;
}

static void check_delegation(void)
{
    EGLAttrib value = 0;
    EGLint khr_value = 0;
    atomic_store(&r_eglClientWaitSync, vendor_client);
    atomic_store(&r_eglClientWaitSyncKHR, vendor_client);
    atomic_store(&r_eglWaitSync, vendor_server);
    atomic_store(&r_eglWaitSyncKHR, vendor_server_khr);
    atomic_store(&r_eglGetSyncAttrib, vendor_attrib);
    atomic_store(&r_eglGetSyncAttribKHR, vendor_attrib_khr);
    assert(h_eglClientWaitSync(NULL, &external, 0, 17) == EGL_TIMEOUT_EXPIRED_KHR);
    assert(h_eglClientWaitSyncKHR(NULL, &external, 0, 17) == EGL_TIMEOUT_EXPIRED_KHR);
    assert(h_eglWaitSync(NULL, &external, 0) == EGL_TRUE);
    assert(h_eglWaitSyncKHR(NULL, &external, 0) == EGL_TRUE);
    assert(h_eglGetSyncAttrib(NULL, &external, EGL_SYNC_STATUS_KHR, &value));
    assert(h_eglGetSyncAttribKHR(NULL, &external, EGL_SYNC_STATUS_KHR, &khr_value));
    assert(value == EGL_UNSIGNALED_KHR && khr_value == value && delegates == 6 && !polls);
}

static void check_limits(EGLSync s)
{
    /* Interrupted waits retain their original deadline across a second boundary. */
    scenario = INTERRUPTED;
    polls = 0;
    elapsed_ms = 998;
    assert(h_eglClientWaitSync(NULL, s, 0, 10000000) == EGL_TIMEOUT_EXPIRED_KHR);
    assert(polls == 2);
    scenario = LONG_WAIT;
    polls = 0;
    EGLTimeKHR ns = (uint64_t)INT_MAX * 1000000 + 1;
    assert(h_eglClientWaitSyncKHR(NULL, s, 0, ns) == EGL_TIMEOUT_EXPIRED_KHR);
    assert(polls == 2);

    /* Invalid guard calls must not escape to the real vendor. */
    scenario = READY;
    polls = 0;
    EGLint value = -1;
    assert(h_eglClientWaitSync(NULL, s, 2, 0) == EGL_FALSE);
    assert(h_eglWaitSyncKHR(NULL, s, 1) == EGL_FALSE);
    assert(!h_eglGetSyncAttrib(NULL, s, EGL_SYNC_STATUS_KHR, NULL));
    assert(!h_eglGetSyncAttribKHR(NULL, s, -1, &value) && value == -1);
    assert(!polls && !copied && delegates == 6);
}

static void check_imported(int khr)
{
    const EGLint attrs_khr[] = { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, ORIGINAL, EGL_NONE };
    const EGLAttrib attrs[] = { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, ORIGINAL, EGL_NONE };
    imported = 1;
    EGLSync s = khr ? h_eglCreateSyncKHR(NULL, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs_khr)
                    : h_eglCreateSync(NULL, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
    assert(s);
    for (scenario = READY; scenario <= INFO_ERROR; ++scenario) {
        polls = 0;
        EGLint client = khr ? h_eglClientWaitSyncKHR(NULL, s, 0, 1000000)
                            : h_eglClientWaitSync(NULL, s, 0, 1000000);
        EGLint server = khr ? h_eglWaitSyncKHR(NULL, s, 0) : (EGLint)h_eglWaitSync(NULL, s, 0);
        EGLint value_khr = -1;
        EGLAttrib value = -1;
        EGLBoolean ok = khr ? h_eglGetSyncAttribKHR(NULL, s, EGL_SYNC_STATUS_KHR, &value_khr)
                            : h_eglGetSyncAttrib(NULL, s, EGL_SYNC_STATUS_KHR, &value);
        if (khr)
            value = value_khr;
        EGLint want_client = scenario == READY ? EGL_CONDITION_SATISFIED_KHR :
                             scenario == PENDING ? EGL_TIMEOUT_EXPIRED_KHR : EGL_FALSE;
        EGLAttrib want_value = scenario == READY ? EGL_SIGNALED_KHR :
                               scenario == PENDING ? EGL_UNSIGNALED_KHR : -1;
        if (client != want_client || server != (scenario == READY) ||
            ok != (scenario == READY || scenario == PENDING) || value != want_value) {
            fprintf(stderr, "%s %s failed (client=%d server=%d query=%u value=%ld)\n",
                    khr ? "KHR" : "core", names[scenario], client, server, ok, (long)value);
            ++failures;
        }
        assert(imported && !copied && delegates == 6);
        if (scenario == PENDING)
            assert(polls == 3);
        if (scenario == DUP_ERROR)
            assert(!polls);
    }
    if (khr && !failures)
        check_limits(s);
    assert(khr ? h_eglDestroySyncKHR(NULL, s) : h_eglDestroySync(NULL, s));
    assert(!imported && !copied);
}

int main(void)
{
    check_delegation();
    check_imported(0);
    check_imported(1);
    if (failures)
        return 1;
    puts("PASS EGL core and KHR fence waits, status, fd ownership and vendor delegation");
    return 0;
}
