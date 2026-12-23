#!/usr/bin/env python3
"""Compile the actual V2 dependency guard with deterministic fake fences."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

source = Path(sys.argv[1]).read_text()
start = source.index("int mtgpu_s30_bound_fences(")
end = source.index("int OSDmaBufExportInfoCreate(", start)
code = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
struct dma_fence { long ret; int status, puts; };
struct mtgpu_s30_sync_ctx { int task, fence_error; long wait_left; };
static struct mtgpu_s30_sync_ctx active;
static int current = 42, locked, calls;
#define spin_lock(p) assert(!locked++)
#define spin_unlock(p) assert(locked-- == 1)
#define list_for_each_entry(v,h,n) for (v=&active; v; v=NULL)
#define pr_info_once(...) ((void)0)
#define kfree(p) free(p)
static long dma_fence_wait_timeout(struct dma_fence *f, bool intr, long left) {
    assert(!locked && intr && left>0 && f->ret<=left);
    calls++;
    return f->ret;
}
static int dma_fence_get_status(struct dma_fence *f) { return f->status; }
static void dma_fence_put(struct dma_fence *f) { assert(!locked && ++f->puts==1); }
""" + source[start:end] + r"""
static void one(unsigned n, int foreign, int fail, int expected) {
    struct dma_fence f[40]={0};
    struct dma_fence **items=calloc(n?n:1, sizeof(*items));
    active=(struct mtgpu_s30_sync_ctx){.task=foreign?43:42,.wait_left=200};
    calls=0;
    for (unsigned i=0;i<n;i++) {
        items[i]=&f[i]; f[i].status=1; f[i].ret=161+i;
    }
    if (fail) {
        if(fail==1) f[1].ret=0;
        if(fail==2) f[1].ret=-EINTR;
        if(fail==3) f[1].status=-EIO;
    }
    unsigned cnt=n;
    assert(mtgpu_s30_bound_fences(0,&cnt,&items)==expected);
    assert(!locked && active.fence_error==expected);
    if(foreign || n<2) assert(cnt==n && !calls);
    else if(!fail) assert(cnt==1 && items[0]==&f[0] && active.wait_left==162);
    if(fail) assert(!cnt && !items);
    for(unsigned i=0;i<cnt;i++) dma_fence_put(items[i]);
    free(items);
    for(unsigned i=0;i<n;i++) assert(f[i].puts==1);
}
int main(void) {
    for(unsigned i=0;i<40;i++) {
        one(i,0,0,0); one(i,1,0,0);
        if (i>1) { one(i,0,1,-ETIMEDOUT); one(i,0,2,-EINTR); one(i,0,3,-EIO); }
    }
    struct dma_fence **p=(void*)1;
    unsigned n=0;
    active=(struct mtgpu_s30_sync_ctx){.task=42,.wait_left=200};
    assert(mtgpu_s30_bound_fences(-ENOMEM,&n,&p)==-ENOMEM);
    assert(!p && n==0 && active.fence_error==-ENOMEM);
    puts("PASS: 195 zero/single/multiple, foreign task, timeout, interrupt, status and allocation cases");
}
"""
with tempfile.TemporaryDirectory(dir=Path.cwd()) as directory:
    path = Path(directory) / 'fences'
    subprocess.run([os.getenv('CC','cc'), '-x', 'c', '-O1', '-g', '-Wall', '-Wextra',
                    '-Werror', '-fsanitize=address,undefined','-fno-sanitize-recover=all',
                    '-fno-omit-frame-pointer', '-o', str(path), '-'], input=code, text=True, check=True)
    env = os.environ.copy()
    env.pop('LD_PRELOAD', None)
    subprocess.run([str(path)],check=True,env=env)
