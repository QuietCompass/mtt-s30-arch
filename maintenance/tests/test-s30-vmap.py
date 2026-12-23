#!/usr/bin/env python3
"""Exercise the actual PVR dma_buf_ops table and vmap wrappers in userspace.

Use: python3 test-s30-vmap.py osfunc.c [--legacy-source old-osfunc.c]
The mock mirrors the 3.1.0 by-value ABI. It never invokes kernel code.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("source", type=Path)
parser.add_argument("--legacy-source", type=Path)
parser.add_argument("--sanitize", action="store_true")
args = parser.parse_args()

header = r"""
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stddef.h>
#define OS_STRUCT_IOSYS_MAP_EXIST 1
struct iosys_map { void *vaddr; };
struct dma_buf { int unused; };
struct dma_buf_ops {
    void (*attach)(void), (*map_dma_buf)(void), (*unmap_dma_buf)(void);
    void (*release)(void), (*mmap)(void);
    int (*vmap)(struct dma_buf *, struct iosys_map *);
    void (*vunmap)(struct dma_buf *, struct iosys_map *);
};
static void PVRDmaBufOpsAttach(void) {}
static void PVRDmaBufOpsMapWrapper(void) {}
static void PVRDmaBufOpsUnmapWrapper(void) {}
static void PVRDmaBufOpsReleaseWrapper(void) {}
static void PVRDmaBufOpsMMap(void) {}
static int map_calls, unmap_calls;
static void iosys_map_set_vaddr(struct iosys_map *map, void *p) { map->vaddr=p; }
static int DmaBufOpsVMap(struct dma_buf *db, void *p)
{
    /* Vendor core stores the PMR mapping in its own local variable. */
    static int page;
    assert(db && !p);
    p=&page;
    assert(p);
    map_calls++;
    return 0;
}
static void DmaBufOpsVUnmap(struct dma_buf *db) { assert(db); unmap_calls++; }
"""
checks = r"""
int main(void)
{
    struct dma_buf db={0};
    struct iosys_map map={0};
    const struct dma_buf_ops *o=OSGetPvrDmaBufOps();
    assert(o==&sPVRDmaBufOps);
    assert(o->attach==PVRDmaBufOpsAttach && o->map_dma_buf==PVRDmaBufOpsMapWrapper);
    assert(o->unmap_dma_buf==PVRDmaBufOpsUnmapWrapper);
    assert(o->release==PVRDmaBufOpsReleaseWrapper && o->mmap==PVRDmaBufOpsMMap);
    /* As in dma_buf_vmap(), reject a missing callback before touching the PMR. */
    int ret=o->vmap ? o->vmap(&db,&map) : -EINVAL;
#if EXPECT_OLD
    assert(!ret && !map.vaddr && map_calls==1 && !unmap_calls);
    puts("CONTROL: original callback returned success with NULL map in the ABI mock");
#else
    assert(!o->vmap && !o->vunmap && ret==-EINVAL);
    assert(!map_calls && !unmap_calls);
    puts("PASS: optional PVR kernel vmap pair omitted, attach/map/unmap/release/mmap preserved");
#endif
    return 0;
}
"""


def run(source, legacy):
    contents = source.read_text()
    pos = contents.index("int PVRDmaBufOpsVMap(")
    start = contents.rindex("#if ", 0, pos)
    wrappers = contents[start:contents.index("void *OSGetDmaBufAddrFromPrivdata(", pos)]
    start = contents.index("static const struct dma_buf_ops sPVRDmaBufOps = {")
    ops = contents[start:contents.index("DEFINE_MUTEX(g_sOSHashLock)", start)]
    with tempfile.TemporaryDirectory(prefix="s30-vmap-", dir=Path.cwd()) as d:
        c, exe = Path(d)/"vmap.c", Path(d)/"vmap"
        c.write_text(header + wrappers + ops + checks)
        flags = ["-std=gnu11", "-g", "-Wall", "-Wextra", "-Werror",
                 "-Wno-unused-parameter", f"-DEXPECT_OLD={int(legacy)}"]
        if args.sanitize:
            flags += ["-O1", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                      "-fno-sanitize-recover=all"]
        else:
            flags += ["-O2"]
        env = {**os.environ, "TMPDIR": d}
        env.pop("LD_PRELOAD", None)
        subprocess.run([os.getenv("CC", "cc"), *flags, str(c), "-o", str(exe)],
                       check=True, env=env)
        subprocess.run([str(exe)], check=True, env=env)


if args.legacy_source:
    run(args.legacy_source, True)
run(args.source, False)
