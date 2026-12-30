// SPDX-License-Identifier: MIT
/* Unit test. Compile without libdrm or Wayland libraries. All protocol and
 * device calls in this translation unit are stubs, no display or DRM needed. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>
#include "linux-dmabuf-v1-client-protocol.h"

enum scenario {
    VALID, OLD_PROTOCOL, LEGACY_DRM, NO_DMABUF, BAD_SIZE, NOT_DONE,
    UNRESOLVED, OTHER_GPU, NO_RENDER_NODE, OPEN_ERROR, PRIMARY_NODE,
    FD_INFO_ERROR, DIFFERENT_DEVICE, DISCONNECTED, EXISTING_FD, SOFTWARE_MODE,
    OTHER_LISTENER, NO_QUEUE, ADD_FAILED, NO_DISPLAY_NODE, OPEN_DISPLAY_ERROR,
    WRONG_DISPLAY_NODE, DIFFERENT_DISPLAY_DEVICE, NO_DUMB, NO_PRIME, NO_CAP, NUM_TESTS
};

static enum scenario test;
static int opens, closes, tables, roundtrips, refs, proxies, add_calls;
static unsigned char state[232];
static char tokens[10];
static void *display = &tokens[0], *wrapper = &tokens[1], *queue = &tokens[2];
static void *registry = &tokens[3], *dmabuf = &tokens[4], *feedback = &tokens[5];
static void *discovery;
static const dev_t announced = 12345;
static const int node_fd = 501, table_fd = 502, display_fd = 503;

static void set_ptr(size_t offset, void *ptr) { memcpy(state + offset, &ptr, sizeof(ptr)); }

static int test_open(const char *path, int flags)
{
    assert(flags == (O_RDWR | O_CLOEXEC));
    if (!strcmp(path, "test-render-node")) {
        if (test == OPEN_ERROR) return -1;
        opens++;
        return node_fd;
    }
    assert(!strcmp(path, "test-display-node"));
    if (test == OPEN_DISPLAY_ERROR) return -1;
    opens++;
    return display_fd;
}

static int test_close(int fd)
{
    if (fd == table_fd)
        tables++;
    else {
        assert(fd == node_fd || fd == display_fd);
        closes++;
    }
    return 0;
}

int drmGetDeviceFromDevId(dev_t device, uint32_t flags, drmDevicePtr *out)
{
    assert(device == announced && flags == 0);
    if (test == UNRESOLVED)
        return -1;
    static char *nodes[DRM_NODE_MAX] = {[DRM_NODE_RENDER] = "test-render-node",
                                         [DRM_NODE_PRIMARY] = "test-display-node"};
    static drmPciDeviceInfo pci;
    static drmDevice card = {.bustype = DRM_BUS_PCI, .nodes = nodes, .deviceinfo.pci = &pci};
    pci.vendor_id = test == OTHER_GPU ? 0xaaaa : 0x1ed5;
    pci.device_id = 0x0102;
    card.available_nodes = test == NO_RENDER_NODE ? 0 : (1 << DRM_NODE_RENDER);
    if (test != NO_DISPLAY_NODE) card.available_nodes |= 1 << DRM_NODE_PRIMARY;
    *out = &card;
    refs++;
    return 0;
}

int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *out)
{
    static drmDevice actual;
    assert((fd == node_fd || fd == display_fd) && flags == 0);
    actual.bustype = fd;
    if (test == FD_INFO_ERROR)
        return -1;
    *out = &actual;
    refs++;
    return 0;
}

int drmGetNodeTypeFromFd(int fd)
{
    if (fd == display_fd) return test == WRONG_DISPLAY_NODE ? DRM_NODE_RENDER : DRM_NODE_PRIMARY;
    assert(fd == node_fd);
    return test == PRIMARY_NODE ? DRM_NODE_PRIMARY : DRM_NODE_RENDER;
}

int drmDevicesEqual(drmDevicePtr a, drmDevicePtr b)
{
    assert(a && b);
    if (b->bustype == display_fd) return test != DIFFERENT_DISPLAY_DEVICE;
    return test != DIFFERENT_DEVICE;
}

int drmGetCap(int fd, uint64_t name, uint64_t *out)
{
    assert(fd == display_fd);
    if (test == NO_CAP) return -1;
    if (name == DRM_CAP_DUMB_BUFFER) *out = test != NO_DUMB;
    else {
        assert(name == DRM_CAP_PRIME);
        *out = test == NO_PRIME ? DRM_PRIME_CAP_IMPORT : DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
    }
    return 0;
}

void drmFreeDevice(drmDevicePtr *ptr)
{
    assert(*ptr);
    refs--;
    *ptr = NULL;
}

struct wl_display *wl_proxy_get_display(struct wl_proxy *p) { (void)p; return display; }
struct wl_event_queue *wl_proxy_get_queue(const struct wl_proxy *p)
{
    (void)p;
    return test == NO_QUEUE ? NULL : queue;
}
const char *wl_proxy_get_class(struct wl_proxy *p)
{
    (void)p;
    return test == OTHER_LISTENER ? "wl_buffer" : "wl_registry";
}
int wl_proxy_add_listener(struct wl_proxy *p, void (**impl)(void), void *data)
{
    assert(p == registry && !impl && data == state);
    add_calls++;
    return test == ADD_FAILED ? -1 : 0;
}

const struct wl_interface zwp_linux_dmabuf_v1_interface = {.name = "zwp_linux_dmabuf_v1"};

static void *test_registry(void *w) { assert(w == wrapper); proxies++; return registry; }
static int test_listener(void *p, const void *ops, void *data)
{
    assert(ops && (p == registry || p == feedback));
    discovery = data;
    return 0;
}
static void *test_bind(void *p, uint32_t name, const void *iface, uint32_t version)
{
    assert(p == registry && name == 9 && iface && version == 4);
    proxies++;
    return dmabuf;
}
static void *test_feedback(void *p) { assert(p == dmabuf); proxies++; return feedback; }
static void test_destroy(void *p) { assert(p); proxies--; }

#define open test_open
#define close test_close
#define wl_display_get_registry test_registry
#define wl_registry_add_listener test_listener
#define wl_registry_bind test_bind
#define zwp_linux_dmabuf_v1_get_default_feedback test_feedback
#define zwp_linux_dmabuf_feedback_v1_add_listener test_listener
#define zwp_linux_dmabuf_feedback_v1_destroy test_destroy
#define zwp_linux_dmabuf_v1_destroy test_destroy
#define wl_registry_destroy test_destroy
#include "wsi_dmabuf.c"

int wl_display_roundtrip_queue(struct wl_display *d, struct wl_event_queue *q)
{
    assert(d == display && q == queue);
    if (++roundtrips == 1) {
        if (test == DISCONNECTED)
            return -1;
        if (test == LEGACY_DRM)
            set_ptr(DRM, &tokens[6]);
        if (test != NO_DMABUF) {
            set_ptr(DMABUF, &tokens[7]);
            registry_ops.global(discovery, registry, 9, "zwp_linux_dmabuf_v1",
                                test == OLD_PROTOCOL ? 3 : 6);
        }
    } else {
        assert(roundtrips == 2);
        struct wl_array array = {.data = (void *)&announced,
                                 .size = test == BAD_SIZE ? 1 : sizeof(announced)};
        feedback_ops.format_table(discovery, feedback, table_fd, 128);
        feedback_ops.main_device(discovery, feedback, &array);
        if (test != NOT_DONE)
            feedback_ops.done(discovery, feedback);
    }
    return 0;
}

int main(void)
{
    for (test = VALID; test < NUM_TESTS; test++) {
        memset(state, 0, sizeof(state));
        opens = closes = tables = roundtrips = refs = proxies = add_calls = 0;
        set_ptr(DISPLAY, display);
        set_ptr(WRAPPER, wrapper);
        set_ptr(QUEUE, queue);
        state[SOFTWARE] = test == SOFTWARE_MODE;
        int original = test == EXISTING_FD ? 55 : -1;
        memcpy(state + FD, &original, sizeof(original));
        int result = mtgpu_wsi_listener(registry, NULL, state);
        assert(result == (test == ADD_FAILED ? -1 : 0));
        int current;
        memcpy(&current, state + FD, sizeof(current));
        assert(current == (test == VALID ? display_fd : original));
        assert(state[AUTHENTICATED] == (test == VALID));
        assert(opens - closes == (test == VALID));
        assert(!refs && !proxies && add_calls == 1);
        assert(tables == (roundtrips == 2));
    }
    printf("%d offline WSI scenarios passed\n", NUM_TESTS);
    return 0;
}
