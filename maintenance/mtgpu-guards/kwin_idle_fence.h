/* SPDX-License-Identifier: MIT */
#ifndef S30_KWIN_IDLE_FENCE_H
#define S30_KWIN_IDLE_FENCE_H

/* Empty one-page DMA-BUF, never mapped, imported by a GPU or sent
 * to Wayland. Only used to obtain a signalled sync_file after glFinish. */
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/udmabuf.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/sync_file.h>
#include <sys/mman.h>

static int kwin_idle_page(void)
{
    long size = sysconf(_SC_PAGESIZE);
    if (size <= 0)
        return -1;
    int dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (dev < 0)
        return -1;
    int page = memfd_create("s30-idle", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    int fd = -1;
    if (page >= 0) {
        if (!ftruncate(page, size) &&
            !fcntl(page, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)) {
            struct udmabuf_create create = { .memfd = page, .flags = UDMABUF_FLAGS_CLOEXEC, .size = size };
            fd = ioctl(dev, UDMABUF_CREATE, &create);
        }
        close(page);
    }
    close(dev);
    return fd;
}

static int kwin_signalled_sync(int dma)
{
    struct dma_buf_export_sync_file exp = { .flags = DMA_BUF_SYNC_READ, .fd = -1 };
    if (dma < 0 || ioctl(dma, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exp) || exp.fd < 0)
        return -1;
    struct sync_file_info info = {0};
    struct pollfd poll_fd = { .fd = exp.fd, .events = POLLIN };
    if (!ioctl(exp.fd, SYNC_IOC_FILE_INFO, &info) && info.status == 1 &&
        poll(&poll_fd, 1, 0) == 1 && poll_fd.revents == POLLIN &&
        fcntl(exp.fd, F_GETFD) == FD_CLOEXEC)
        return exp.fd;
    close(exp.fd);
    return -1;
}

/* Caller holds g_state_lock. No token until a context has finished.
 * No fd associated with a drawing target passes through this function. */
static int kwin_completed_fence_locked(void)
{
    static int idle = -1, attempted;
    if (!attempted) {
        attempted = 1;
        if (program_invocation_short_name && !strcmp(program_invocation_short_name, "kwin_wayland"))
            idle = kwin_idle_page();
    }
    if (idle < 0)
        return -1;
    int fence = kwin_signalled_sync(idle);
    if (fence < 0) {
        close(idle);
        idle = -1;
    }
    return fence;
}
#endif
