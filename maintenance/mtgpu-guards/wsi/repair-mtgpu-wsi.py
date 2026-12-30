#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Route only MUSA 3.1.0 WSI's Wayland listener import to its DMA-BUF helper."""
import hashlib
import struct
import sys
from pathlib import Path

ORIGINAL_SHA = '81cde7186d3b91965689692109319cb6c9f8c26cf13a095971feb3ba072c2c84'
REPAIRED_SHA = '78c9b80f79ea322fb921dfdb685242c9435cabf61f4bd4ffc14f6633743f5dff'


def repair(target):
    data = bytearray(target.read_bytes())
    digest = hashlib.sha256(data).hexdigest()
    if digest == REPAIRED_SHA:
        print('Already repaired:', target)
        return
    if digest != ORIGINAL_SHA:
        raise ValueError(f'Unexpected SHA256 for {target}: {digest}')

    # Keep the entire ELF layout (including PT_GNU_RELRO and .text) intact.
    # The helper itself links libwayland-client.so.0. It exports just one
    # symbol, not any wl_* symbols that other clients could pick up.
    for offset, old, new in (
        (0xA5AF, b'libwayland-client.so.0', b'libmtgpu_wsi_dmabuf.so'),
        (0x9D9E, b'wl_proxy_add_listener', b'mtgpu_wsi_listener'),
    ):
        if data[offset:offset + len(old) + 1] != old + b'\0' or len(new) > len(old):
            raise ValueError(f'Unexpected .dynstr entry at {offset:#x}')
        data[offset:offset + len(old)] = new.ljust(len(old), b'\0')

    # .hash at 0x1f0, 999 buckets and 668 chain entries. The SysV ELF hash
    # of the old symbol maps to bucket 707, whose sole entry is dynsym #224.
    # The renamed symbol maps to the previously empty bucket 417.
    for bucket, old, new in ((707, 224, 0), (417, 0, 224)):
        offset = 0x1F8 + 4 * bucket
        if struct.unpack_from('<I', data, offset)[0] != old:
            raise ValueError(f'Unexpected .hash bucket {bucket}')
        struct.pack_into('<I', data, offset, new)
    if hashlib.sha256(data).hexdigest() != REPAIRED_SHA:
        raise ValueError('WSI repair verification failed')
    target.write_bytes(data)
    print('Repaired Wayland WSI device discovery:', target)


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit('Usage: repair-mtgpu-wsi.py <libmusa_mesa_wsi.so.0.0.0>')
    repair(Path(sys.argv[1]))
