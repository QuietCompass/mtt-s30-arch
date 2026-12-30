// SPDX-License-Identifier: MIT
/* Private entry point for MUSA 3.1.0's libmusa_mesa_wsi only.
 *
 * The vendor's Mesa 21.2.1 WSI uses linux-dmabuf v3 for formats and buffers,
 * but obtains the device fd for native image allocation from wl_drm only.
 * On compositors without wl_drm, resolve linux-dmabuf v4 main_device to
 * a rendering device and its associated display node. Preserve the vendor's checks, format filtering, image
 * allocation, and ownership of the fd. Never intercept libwayland globally.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>
#include "linux-dmabuf-v1-client-protocol.h"

/* Offsets from struct wsi_wl_display in the hash-pinned vendor ELF's DWARF.
 * Use memcpy for private fields to avoid aliasing the vendor's struct. */
enum {
    DISPLAY = 0, WRAPPER = 8, QUEUE = 16, DRM = 56, DMABUF = 96,
    FD = 208, AUTHENTICATED = 212, SOFTWARE = 228
};

static void *get_ptr(const unsigned char *data, size_t offset)
{
    void *p;
    memcpy(&p, data + offset, sizeof(p));
    return p;
}

struct discovery {
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct zwp_linux_dmabuf_feedback_v1 *feedback;
    dev_t device;
    bool have_device, done;
};

typedef struct zwp_linux_dmabuf_feedback_v1 Feedback;
static void feedback_done(void *data, Feedback *fb)
{
    (void)fb;
    ((struct discovery *)data)->done = true;
}

static void format_table(void *data, Feedback *fb, int32_t fd, uint32_t size)
{
    (void)data; (void)fb; (void)size;
    /* Format selection is still performed by the vendor's v3 listener. */
    close(fd);
}

static void main_device(void *data, Feedback *fb, struct wl_array *device)
{
    (void)fb;
    struct discovery *d = data;
    d->done = false;
    d->have_device = device->size == sizeof(d->device);
    if (d->have_device)
        memcpy(&d->device, device->data, sizeof(d->device));
}

static void tranche_done(void *data, Feedback *fb)
{
    (void)data; (void)fb;
}

static void tranche_array(void *data, Feedback *fb, struct wl_array *array)
{
    (void)data; (void)fb; (void)array;
}

static void tranche_flags(void *data, Feedback *fb, uint32_t flags)
{
    (void)data; (void)fb; (void)flags;
}

static const struct zwp_linux_dmabuf_feedback_v1_listener feedback_ops = {
    .done = feedback_done, .format_table = format_table,
    .main_device = main_device, .tranche_done = tranche_done,
    .tranche_target_device = tranche_array, .tranche_formats = tranche_array,
    .tranche_flags = tranche_flags,
};

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version)
{
    struct discovery *d = data;
    if (version < 4 || d->dmabuf || strcmp(interface, zwp_linux_dmabuf_v1_interface.name))
        return;
    d->dmabuf = wl_registry_bind(registry, name, &zwp_linux_dmabuf_v1_interface, 4);
    if (!d->dmabuf)
        return;
    d->feedback = zwp_linux_dmabuf_v1_get_default_feedback(d->dmabuf);
    if (d->feedback)
        zwp_linux_dmabuf_feedback_v1_add_listener(d->feedback, &feedback_ops, d);
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener registry_ops = {
    .global = global, .global_remove = global_remove,
};

static int open_node(drmDevicePtr device, int type)
{
    drmDevicePtr actual = NULL;
    if (!(device->available_nodes & (1 << type)))
        return -1;
    int fd = open(device->nodes[type], O_RDWR | O_CLOEXEC);
    if (fd >= 0 && (drmGetNodeTypeFromFd(fd) != type ||
                    drmGetDevice2(fd, 0, &actual) != 0 ||
                    !drmDevicesEqual(device, actual))) {
        close(fd);
        fd = -1;
    }
    if (actual)
        drmFreeDevice(&actual);
    return fd;
}

/* linux-dmabuf itself has no wl_drm authentication handshake. Verify that
 * this process can actually render on the advertised device. Independently
 * obtain a display fd for the MUSA ICD's scanout allocator. The ICD selects
 * the BO allocator using the node type of wsi_*_info2.display_fd. Its primary
 * path uses CREATE_DUMB and PRIME export, then imports the result for Vulkan.
 * It does not need DRM master, a modeset or a legacy wl_drm object. */
static int open_display_node(dev_t device)
{
    drmDevicePtr advertised = NULL;
    int fd = -1;
    if (drmGetDeviceFromDevId(device, 0, &advertised) != 0)
        return -1;
    if (advertised->bustype != DRM_BUS_PCI ||
        !advertised->deviceinfo.pci ||
        advertised->deviceinfo.pci->vendor_id != 0x1ed5 ||
        advertised->deviceinfo.pci->device_id != 0x0102)
        goto out;
    int render = open_node(advertised, DRM_NODE_RENDER);
    if (render < 0)
        goto out;
    close(render);
    fd = open_node(advertised, DRM_NODE_PRIMARY);
    uint64_t dumb = 0, prime = 0;
    if (fd >= 0 && (drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &dumb) || !dumb ||
                    drmGetCap(fd, DRM_CAP_PRIME, &prime) ||
                    !(prime & DRM_PRIME_CAP_EXPORT))) {
        close(fd);
        fd = -1;
    }
out:
    drmFreeDevice(&advertised);
    return fd;
}

static void discover_device(struct wl_proxy *proxy, unsigned char *data)
{
    struct wl_display *display = wl_proxy_get_display(proxy);
    struct wl_event_queue *queue = wl_proxy_get_queue(proxy);
    struct wl_display *wrapper = get_ptr(data, WRAPPER);
    if (!display || !queue || !wrapper || get_ptr(data, DISPLAY) != display ||
        get_ptr(data, QUEUE) != queue || data[SOFTWARE])
        return;

    /* The vendor's private event queue isolates these synchronous queries from
     * application callbacks. Keep the extra registry alive only for discovery. */
    struct discovery d = {0};
    struct wl_registry *registry = wl_display_get_registry(wrapper);
    if (!registry)
        return;
    if (wl_registry_add_listener(registry, &registry_ops, &d) < 0 ||
        wl_display_roundtrip_queue(display, queue) < 0 ||
        !d.feedback || get_ptr(data, DRM) || !get_ptr(data, DMABUF) ||
        wl_display_roundtrip_queue(display, queue) < 0 ||
        !d.done || !d.have_device || get_ptr(data, DRM))
        goto out;

    int oldfd;
    memcpy(&oldfd, data + FD, sizeof(oldfd));
    if (oldfd != -1 || data[AUTHENTICATED])
        goto out;
    int fd = open_display_node(d.device);
    if (fd >= 0) {
        /* The access check above is on the real render node. This private
         * boolean does not grant DRM privileges. The fd passed on to native
         * image allocation is owned and closed by wsi_wl_display_finish. */
        memcpy(data + FD, &fd, sizeof(fd));
        data[AUTHENTICATED] = 1;
    }
out:
    if (d.feedback)
        zwp_linux_dmabuf_feedback_v1_destroy(d.feedback);
    if (d.dmabuf)
        zwp_linux_dmabuf_v1_destroy(d.dmabuf);
    wl_registry_destroy(registry);
}

__attribute__((visibility("default")))
int mtgpu_wsi_listener(struct wl_proxy *proxy, void (**implementation)(void), void *data)
{
    int result = wl_proxy_add_listener(proxy, implementation, data);
    /* Only the two registry listeners installed by wsi_wl_display_init
     * (normal and inlined) receive struct wsi_wl_display as user data. */
    if (result == 0 && data && !strcmp(wl_proxy_get_class(proxy), "wl_registry"))
        discover_device(proxy, data);
    return result;
}
