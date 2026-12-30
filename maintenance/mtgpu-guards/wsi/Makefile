CC ?= gcc
override CFLAGS += -O2 -Wall -Wextra -Werror -fPIC -fvisibility=hidden

DMA_XML := $(shell pkg-config --variable=pkgdatadir wayland-protocols)/stable/linux-dmabuf/linux-dmabuf-v1.xml

libmtgpu_wsi_dmabuf.so: wsi_dmabuf.c linux-dmabuf-v1-client-protocol.h linux-dmabuf-v1-protocol.c
	$(CC) $(CFLAGS) -shared -Wl,-z,defs,-soname,$@ -o $@ wsi_dmabuf.c linux-dmabuf-v1-protocol.c $(LDFLAGS) $(shell pkg-config --cflags --libs wayland-client libdrm)

linux-dmabuf-v1-client-protocol.h: $(DMA_XML)
	wayland-scanner client-header $< $@

linux-dmabuf-v1-protocol.c: $(DMA_XML)
	wayland-scanner private-code $< $@

clean:
	rm -f test_wsi_dmabuf libmtgpu_wsi_dmabuf.so linux-dmabuf-v1-client-protocol.h linux-dmabuf-v1-protocol.c

.PHONY: check
check: linux-dmabuf-v1-client-protocol.h
	$(CC) $(CFLAGS) -UNDEBUG $(shell pkg-config --cflags wayland-client libdrm) test_wsi_dmabuf.c -o test_wsi_dmabuf
	./test_wsi_dmabuf
