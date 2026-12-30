CC ?= gcc
override CFLAGS += -O2 -Wall -Wextra -Werror -fPIC -fvisibility=hidden
LIBS = -ldl -lpthread

ALL_LIBS = libEGL_mtgpu_guard.so libEGL_mtt_mesa_guard.so libVK_MT_guard.so libmtgpu_pipewire_guard.so mtgpu_drv_video.so

all: $(ALL_LIBS) wsi-helper

.PHONY: wsi-helper
wsi-helper:
	$(MAKE) -C wsi

libEGL_mtgpu_guard.so: egl_guard.c mtgpu_guard_common.h kwin_idle_fence.h
	$(CC) $(CFLAGS) -DGUARD_TARGET_PATH='"/usr/lib/libEGL_mtgpu.so.0"' egl_guard.c -o $@ -shared $(LDFLAGS) $(LIBS)

libEGL_mtt_mesa_guard.so: egl_guard.c mtgpu_guard_common.h kwin_idle_fence.h
	$(CC) $(CFLAGS) -DGUARD_TARGET_PATH='"$$ORIGIN/libEGL_s30_wayland.so.0"' -DS30_WAYLAND_BRIDGE egl_guard.c -o $@ -shared $(LDFLAGS) $(LIBS)

libVK_MT_guard.so: vk_guard.c mtgpu_guard_common.h
	$(CC) $(CFLAGS) -DGUARD_VK_TARGET_PATH='"/usr/lib/libVK_MT.so"' vk_guard.c -o $@ -shared $(LDFLAGS) $(LIBS)

libmtgpu_pipewire_guard.so: pipewire_guard.c mtgpu_guard_common.h
	$(CC) $(CFLAGS) pipewire_guard.c -o $@ -shared $(LDFLAGS) $(LIBS)

mtgpu_drv_video.so: mtgpu_drv_video_wrap.c
	$(CC) $(CFLAGS) mtgpu_drv_video_wrap.c -o $@ -shared $(LDFLAGS) $(LIBS)

.PHONY: check-kwin
check-kwin: test_kwin_idle.c kwin_idle_fence.h
	$(CC) $(CFLAGS) -UNDEBUG test_kwin_idle.c -o test_kwin_idle
	./test_kwin_idle

.PHONY: check-wait
check-wait: test_fence_wait.c egl_guard.c mtgpu_guard_common.h kwin_idle_fence.h
	$(CC) $(CFLAGS) -UNDEBUG test_fence_wait.c -o test_fence_wait $(LDFLAGS) $(LIBS)
	./test_fence_wait

clean:
	rm -f test_kwin_idle test_fence_wait
	$(MAKE) -C wsi clean
	rm -f $(ALL_LIBS)
