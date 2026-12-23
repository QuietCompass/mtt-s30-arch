#!/usr/bin/env python3
"""Run the exact 3.1.0 V2 guard and export hooks against mock kernel objects.

Use: python3 test-s30-sync.py path/to/src/pvr/osfunc.c
Runs entirely in userspace. No driver, device, root, or network is required.
The binary-side mock mirrors the pinned 3.1.0 x86-64 ABI. It cannot exercise
firmware, real ww_mutex locking, or the vendor's own fence processing.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

header = r"""
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint8_t u8;
#define KERNEL_VERSION(a,b,c) (((a)<<16) | ((b)<<8) | (c))
#define LINUX_VERSION_CODE KERNEL_VERSION(7,3,9)
#define ERR_PTR(v) ((void *)(intptr_t)(v))
#define IS_ERR_OR_NULL(x) (!(x) || (uintptr_t)(x) >= (uintptr_t)-4095)
#define GFP_KERNEL 0
#define msecs_to_jiffies(x) ((long)(x))
#define WARN_ON_ONCE(x) (!!(x))
#define pr_info_once(...) do { if (0) fprintf(stderr, __VA_ARGS__); } while (0)
#define pr_warn_once(...) pr_info_once(__VA_ARGS__)
#define pr_warn_ratelimited(...) pr_info_once(__VA_ARGS__)
struct task_struct { int dummy; };
static _Thread_local struct task_struct our_task;
#define current (&our_task)
static _Thread_local int alloc_fail = -1;
static _Atomic int allocations;
static void *mock_zalloc(size_t count, size_t size)
{
    if (alloc_fail == 0) { alloc_fail = -1; return NULL; }
    if (alloc_fail > 0) --alloc_fail;
    void *p = calloc(count, size);
    assert(p);
    allocations++;
    return p;
}
#define kzalloc(n,mask) mock_zalloc(1,n)
#define kcalloc(n,m,mask) mock_zalloc(n,m)
static void kfree(void *p)
{
    if (p) { allocations--; free(p); }
}
static _Thread_local unsigned locks_held;
#define DEFINE_SPINLOCK(n) pthread_mutex_t n = PTHREAD_MUTEX_INITIALIZER
#define spin_lock(n) do { assert(!pthread_mutex_lock(n)); locks_held++; } while (0)
#define spin_unlock(n) do { assert(locks_held); locks_held--; assert(!pthread_mutex_unlock(n)); } while (0)
struct hlist_node { struct hlist_node *next, **link; };
#define DEFINE_HASHTABLE(name,n) struct hlist_node *name[1U << (n)]
#define list_head hlist_node
#define LIST_HEAD(n) struct list_head *n
static void list_add(struct hlist_node *p, struct hlist_node **head)
{
    p->link = head; p->next = *head;
    if (*head) (*head)->link=&p->next;
    *head=p;
}
static void list_del(struct hlist_node *p)
{
    assert(*p->link==p); *p->link=p->next;
    if (p->next) p->next->link=p->link;
    p->next=NULL; p->link=NULL;
}
#define hash_del(n) list_del(n)
#define bucket(table,key) ((table)[((key)>>3) % (sizeof(table)/sizeof((table)[0]))])
#define hash_add(table,node,key) list_add(node,&bucket(table,key))
#define list_for_each_entry(pos,head,member) \
    for (struct hlist_node *iterator = *(head); \
        iterator && ((pos)=(void *)((char *)iterator - offsetof(__typeof__(*(pos)), member)),1); \
        iterator=iterator->next)
#define hash_for_each_possible(t,p,m,k) list_for_each_entry(p,&bucket(t,k),m)

struct dma_resv { unsigned id; };
struct file { atomic_int f_ref; };
static bool file_ref_get(atomic_int *r)
{
    int old=atomic_load(r);
    while (old>0) if (atomic_compare_exchange_weak(r,&old,old+1)) return true;
    return false;
}
#define file_count(f) atomic_load(&(f)->f_ref)
struct dma_buf_ops { int dummy; };
static const struct dma_buf_ops sPVRDmaBufOps={0};
struct dma_buf_export_info {
    const struct dma_buf_ops *ops;
    void *priv;
    size_t size;
    int flags;
    struct dma_resv *resv;
};
struct dma_buf {
    size_t size;
    struct file *file;
    struct dma_resv *resv;
    void *priv;
    const struct dma_buf_ops *ops;
};
typedef struct PMR { struct dma_buf *db; int refs; } PMR;
static void PMRRefPMR(PMR *p) { assert(p->refs > 0); p->refs++; }
static int PMRUnrefPMR(PMR *p) { assert(!locks_held && p->refs > 0); return --p->refs; }
static struct dma_buf *PMRGetDmaBuf(PMR *pmr) { return pmr->db; }
#define PhysmemGetDmaBuf(p) PMRGetDmaBuf(p)
static void PMRSetDmaBuf(PMR *pmr, void *db) { pmr->db=db; }
static void dma_buf_put(struct dma_buf *db)
{
    assert(!locks_held);
    assert(db && db->file && atomic_fetch_sub(&db->file->f_ref,1)>0);
}
static int releases, exports, export_err, install_error, close_on_install;
static struct dma_buf *export_db, *expected_import;
static int final_detaches;
static struct dma_buf *dma_buf_export(const struct dma_buf_export_info *info)
{
    assert(!locks_held);
    if (expected_import) {
        assert(info->ops==&sPVRDmaBufOps && info->priv);
        assert(info->resv==expected_import->resv);
        assert(file_count(expected_import->file)>=2);
    }
    exports++;
    if (export_err) return ERR_PTR(-EIO);
    assert(export_db && export_db->file && file_count(export_db->file)==1);
    export_db->size=info->size;
    export_db->priv=info->priv;
    export_db->ops=info->ops;
    if (info->resv) export_db->resv=info->resv;
    return export_db;
}
#define O_RDWR 2
static void PVRDmaBufOpsReleaseWrapper(struct dma_buf *db);
static void close_db(struct dma_buf *db)
{
    dma_buf_put(db);
    if (!file_count(db->file)) PVRDmaBufOpsReleaseWrapper(db);
}
static int dma_buf_fd(struct dma_buf *db, int flags)
{
    assert(flags==O_RDWR && db && file_count(db->file)>0);
    if (install_error) return install_error;
    if (close_on_install) { close_db(db); free(db); }
    return 10;
}
static void PVRDmaBufOpsRelease(struct dma_buf *db)
{
    assert(db && !file_count(db->file));
    assert(PMRGetDmaBuf(db->priv)!=db);
    if (expected_import) {
        assert(PMRGetDmaBuf(db->priv)==expected_import);
        assert(db->resv==expected_import->resv && file_count(expected_import->file)>=2);
    }
    if (!PMRUnrefPMR(db->priv) && expected_import) {
        /* The final PMR reference owns the import attachment. Its put
         * must not invalidate the shared reservation during this callback. */
        dma_buf_put(expected_import);
        assert(file_count(expected_import->file)>0);
        assert(db->resv->id==expected_import->resv->id);
        final_detaches++;
    }
    releases++;
}
struct _PVRSRV_DEVICE_NODE_ { int dummy; };
struct mtgpu_buffer_sync_context_v2 { int dummy; };
struct mtgpu_syncobj { int dummy; };
struct mtgpu_buffer_sync_data {
    struct mtgpu_buffer_sync_context_v2 *context;
    u32 count;
    struct dma_buf **dbs;
    u32 *flags;
    u32 check_count;
    void **fences;
    void *update;
    u8 is_pmr;
};
_Static_assert(offsetof(struct mtgpu_buffer_sync_data, count)==8, "V2 count");
_Static_assert(offsetof(struct mtgpu_buffer_sync_data, dbs)==16, "V2 objects");
_Static_assert(offsetof(struct mtgpu_buffer_sync_data, is_pmr)==56, "V2 PMR flag");
#if HAVE_FENCE_ERROR
static _Thread_local int inject_fence_error, failed_submits;
static void mtgpu_buffer_sync_submit_fail(struct mtgpu_buffer_sync_data *d)
{
    /* Vendor fail releases the data but does not put PMR-derived dbs. */
    assert(d && d->is_pmr==1 && d->count);
    failed_submits++;
}
#endif
static int mtgpu_buffer_sync_create_syncobj(struct _PVRSRV_DEVICE_NODE_ *,
    struct mtgpu_buffer_sync_context_v2 *, bool, void *, u32 *, u32,
    struct mtgpu_syncobj **, u32 *, struct mtgpu_syncobj **,
    struct mtgpu_buffer_sync_data **);
"""

tests = r"""
#define MAX 32
static _Thread_local int vendor_calls, vendor_error, run_racy;
static _Thread_local struct mtgpu_buffer_sync_data payload;
static _Thread_local struct dma_buf *copies[MAX];
static _Thread_local u32 flags_seen[MAX];
static _Thread_local struct mtgpu_syncobj obj;
static int mtgpu_buffer_sync_create_syncobj(struct _PVRSRV_DEVICE_NODE_ *dev,
    struct mtgpu_buffer_sync_context_v2 *ctx, bool fd_path, void *handles,
    u32 *flags, u32 count, struct mtgpu_syncobj **checks, u32 *nc,
    struct mtgpu_syncobj **update, struct mtgpu_buffer_sync_data **data)
{
    vendor_calls++;
    if (fd_path) return -EBADF; /* passthrough sentinel */
    if (!dev || !ctx || !handles || !flags || !checks || !nc || !update || !data)
        return -EINVAL;
    if (!count) return 0;
    assert(count<=MAX);
    for (u32 i=0;i<count;i++) {
        if (run_racy) sched_yield();
        PMR *p=((PMR **)handles)[i];
        struct dma_buf *db=mtgpu_s30_physmem_get_dmabuf(p);
        assert(db && db->file && db->resv && file_count(db->file)>=2);
        for (u32 j=0;j<i;j++) if (copies[j]->resv==db->resv) return -EALREADY;
        copies[i]=db;
        flags_seen[i]=flags[i];
    }
    if (vendor_error) return vendor_error;
#if HAVE_FENCE_ERROR
    if (inject_fence_error) {
        struct mtgpu_s30_sync_ctx *s;
        bool found=false;
        spin_lock(&g_s30_sync_ctx_lock);
        list_for_each_entry(s,&g_s30_sync_ctx_list,node) {
            if (s->task==current) {
                assert(!s->fence_error && s->wait_left>0);
                s->fence_error=inject_fence_error;
                found=true;
                break;
            }
        }
        spin_unlock(&g_s30_sync_ctx_lock);
        assert(found);
    }
#endif
    payload=(struct mtgpu_buffer_sync_data){
        .context=ctx,.count=count,.dbs=copies,.flags=flags_seen,.is_pmr=1
    };
    *data=&payload; *nc=0; *update=&obj;
    return 0;
}
static void submit_done(struct mtgpu_buffer_sync_data *d)
{
    assert(d && !d->is_pmr && d->count);
    for (u32 i=0;i<d->count;i++) dma_buf_put(d->dbs[i]);
}
struct _PVRSRV_DEVICE_NODE_ dev;
struct mtgpu_buffer_sync_context_v2 ctx;
static _Thread_local struct mtgpu_syncobj *update_out, *checks[MAX];
static _Thread_local u32 nc;
static _Thread_local struct mtgpu_buffer_sync_data *out;
static int run(PMR **pmrs, u32 *f, u32 n)
{
    nc=88; update_out=&obj; out=&payload;
    return mtgpu_s30_buffer_sync_create_syncobj(&dev,&ctx,false,
        pmrs,f,n,checks,&nc,&update_out,&out);
}
static void check_empty(void)
{
    assert(!nc && !update_out && !out);
}
static void make_db(struct dma_buf *d, struct file *f, struct dma_resv *r)
{
    atomic_store(&f->f_ref,1);
    *d=(struct dma_buf){.file=f,.resv=r};
}
/* Recreate PhysmemExportDmaBuf's pre-ref and both unwind paths. */
static int vendor_export(struct dma_buf_export_info *ei, struct dma_buf *slot,
                         struct dma_buf **out_db)
{
    PMR *pmr=ei->priv;
    PMRRefPMR(pmr);
    export_db=slot;
    struct dma_buf *db=OSDmaBufExport(ei);
    if (IS_ERR_OR_NULL(db)) {
        PMRUnrefPMR(pmr);
        return (int)(intptr_t)db;
    }
    int fd=OSGetDmaBufFd(db);
    if (fd<0) {
        close_db(db);
        PMRUnrefPMR(pmr);
        return fd;
    }
    if (out_db) *out_db=db;
    return fd;
}
static void test_exports(void)
{
    struct file f[6]={0};
    struct dma_resv r[6]={0};
    struct dma_buf d[6]={0};
    struct dma_buf *got=NULL;
    PMR p={.refs=1}, q={.refs=1};
    PMR *in[2]={&p,&p};
    u32 access[2]={0,4};
    struct dma_buf_export_info ei={.ops=&sPVRDmaBufOps,.priv=&p,.flags=O_RDWR,.size=4096};
    for (int i=0;i<6;i++) make_db(&d[i],&f[i],&r[i]);

    alloc_fail=0;
    assert(vendor_export(&ei,NULL,NULL)==-ENOMEM);
    assert(!p.db && p.refs==1 && exports==0 && !allocations);
    export_err=1;
    assert(vendor_export(&ei,NULL,NULL)==-EIO);
    assert(!p.db && p.refs==1 && exports==1 && !allocations);
    export_err=0;
    install_error=-EMFILE;
    assert(vendor_export(&ei,&d[0],NULL)==-EMFILE);
    assert(!p.db && p.refs==1 && exports==2 && !allocations);
    install_error=0;
    make_db(&d[0],&f[0],&r[0]);

    assert(vendor_export(&ei,&d[0],&got)==10 && got==&d[0] && p.db==got);
    assert(p.refs==2 && file_count(&f[0])==1 && exports==3);
    install_error=-EMFILE;
    assert(vendor_export(&ei,NULL,NULL)==-EMFILE);
    assert(p.refs==2 && file_count(&f[0])==1 && exports==3 && p.db==&d[0]);
    install_error=0;
    assert(vendor_export(&ei,NULL,&got)==10 && got==&d[0]);
    assert(p.refs==2 && file_count(&f[0])==2 && exports==3);
    close_db(got);
    assert(p.refs==2 && file_count(&f[0])==1);

    /* Different size, access, explicit reservation and PMR may not alias. */
    ei.size=8192;
    assert(vendor_export(&ei,&d[1],&got)==10 && got==&d[1]);
    ei.size=4096; ei.flags=0;
    assert(vendor_export(&ei,&d[2],&got)==10 && got==&d[2]);
    ei.flags=O_RDWR; ei.resv=&r[3];
    assert(vendor_export(&ei,&d[3],&got)==10 && got==&d[3]);
    ei.resv=NULL; ei.priv=&q;
    assert(vendor_export(&ei,&d[4],&got)==10 && got==&d[4]);
    close_db(got); assert(q.refs==1 && !q.db);
    ei.priv=&p;
    assert(p.refs==5 && exports==7 && p.db==&d[3]);
    assert(vendor_export(&ei,NULL,&got)==10 && got==&d[0] && exports==7);
    close_db(got);
    assert(run(in,access,2)==0 && out && out->count==1 && copies[0]==&d[3]);
    assert(flags_seen[0]==4 && file_count(&f[3])==2);
    /* A sync reference survives the caller's last descriptor. */
    dma_buf_put(&d[3]); assert(file_count(&f[3])==1); submit_done(out);
    assert(!file_count(&f[3])); PVRDmaBufOpsReleaseWrapper(&d[3]);
    assert(p.db==&d[2] && p.refs==4);
    close_db(&d[1]); assert(p.db==&d[2] && p.refs==3);
    close_db(&d[2]); assert(p.db==&d[0] && p.refs==2);
    dma_buf_put(&d[0]);
    int before=vendor_calls;
    assert(!run(in,access,2)); check_empty();
    assert(vendor_calls==before && !file_count(&f[0]));
    /* An export pending release cannot be resurrected. */
    assert(vendor_export(&ei,&d[5],&got)==10 && got==&d[5]);
    PVRDmaBufOpsReleaseWrapper(&d[0]); assert(p.db==&d[5] && p.refs==2);
    close_db(&d[5]); assert(!p.db && p.refs==1 && releases==7);
    assert(!run(in,access,2)); check_empty(); assert(vendor_calls==before);

    /* fd_install may let the other thread close and free db immediately. */
    struct dma_buf *once=malloc(sizeof(*once)); assert(once);
    make_db(once,&f[0],&r[0]);
    close_on_install=1;
    assert(vendor_export(&ei,once,NULL)==10);
    close_on_install=0;
    assert(p.refs==1 && !p.db && !allocations);
    puts("PASS: tracked and reused exports, OOM, fd errors, refcount, fallback and immediate close");
}
static void test_reexport(void)
{
    struct dma_buf_ops other_ops={1};
    struct dma_resv r[5]={{.id=11}};
    struct file f[5]={0};
    struct dma_buf d[5]={0}, *got=NULL;
    for (int i=0;i<5;i++) make_db(&d[i],&f[i],&r[i]);
    d[0].ops=&other_ops; d[0].size=8192;
    d[4].ops=&other_ops; d[4].resv=&r[0]; /* separate file, same reservation */
    PMR p={.db=&d[0],.refs=1}, q={.db=&d[4],.refs=1};
    PMR *in[]={&p,&q};
    u32 access[]={0,1};
    struct dma_buf_export_info ei={.ops=&sPVRDmaBufOps,.priv=&p,.flags=O_RDWR,.size=4096};
    int before=exports;
    expected_import=&d[0];
    assert(!run(in,access,1) && out->count==1 && copies[0]==&d[0]);
    submit_done(out);

    /* Do not invent a fresh reservation if the original cannot be pinned. */
    atomic_store(&f[0].f_ref,0);
    assert(vendor_export(&ei,NULL,NULL)==-ENODEV && !file_count(&f[0]));
    atomic_store(&f[0].f_ref,1);
    d[0].resv=NULL;
    assert(vendor_export(&ei,NULL,NULL)==-ENODEV);
    d[0].resv=&r[0];
    ei.resv=&r[1];
    assert(vendor_export(&ei,NULL,NULL)==-EINVAL);
    ei.resv=NULL;
    alloc_fail=0;
    assert(vendor_export(&ei,NULL,NULL)==-ENOMEM && exports==before);
    assert(p.db==&d[0] && p.refs==1 && file_count(&f[0])==1 && !allocations);
    export_err=1;
    assert(vendor_export(&ei,NULL,NULL)==-EIO);
    export_err=0;
    assert(p.db==&d[0] && p.refs==1 && file_count(&f[0])==1 && !allocations);
    install_error=-EMFILE;
    assert(vendor_export(&ei,&d[1],NULL)==-EMFILE);
    assert(p.db==&d[0] && p.refs==1 && file_count(&f[0])==1 && !allocations);
    install_error=0;
    make_db(&d[1],&f[1],&r[1]);

    /* One reference for the PMR attachment, one for the user's import fd. */
    assert(file_ref_get(&f[0].f_ref));
    assert(vendor_export(&ei,&d[1],&got)==10 && got==&d[1]);
    assert(got->ops==&sPVRDmaBufOps && got->priv==&p && got->size==4096);
    assert(got->resv==&r[0] && !ei.resv && d[0].size==8192 && d[0].ops==&other_ops);
    assert(p.db==&d[0] && p.refs==2 && file_count(&f[0])==3);
    dma_buf_put(&d[0]); /* user closes input first */
    before=exports;
    assert(vendor_export(&ei,NULL,&got)==10 && got==&d[1] && exports==before);
    assert(file_count(&f[1])==2 && file_count(&f[0])==2 && p.refs==2);
    install_error=-EMFILE;
    assert(vendor_export(&ei,NULL,NULL)==-EMFILE);
    install_error=0;
    assert(file_count(&f[1])==2 && file_count(&f[0])==2 && p.refs==2);
    close_db(got);
    assert(!run(in,access,2) && out->count==1 && flags_seen[0]==1);
    assert(copies[0]==&d[1] && copies[0]->resv==&r[0] && file_count(&f[4])==1);
    submit_done(out);

    /* Delayed fput. The alias is dead but its release callback has not run.
     * A submission must hold its own reference to the original file. */
    dma_buf_put(&d[1]);
    assert(!file_count(&f[1]) && !run(in,access,1));
    assert(out && out->count==1 && copies[0]==&d[0] && file_count(&f[0])==3);
    PVRDmaBufOpsReleaseWrapper(&d[1]);
    assert(file_count(&f[0])==2 && p.db==&d[0] && p.refs==1 && !allocations);
    submit_done(out);
    assert(!run(in,access,1) && out && out->count==1 && copies[0]==&d[0]);
    submit_done(out);
    assert(file_count(&f[0])==1);

    /* An old closing alias and its replacement each pin the import. */
    make_db(&d[1],&f[1],&r[1]);
    assert(vendor_export(&ei,&d[1],&got)==10 && got==&d[1]);
    dma_buf_put(got);
    assert(vendor_export(&ei,&d[2],&got)==10 && got==&d[2]);
    assert(p.db==&d[0] && p.refs==3 && file_count(&f[0])==3);
    PVRDmaBufOpsReleaseWrapper(&d[1]);
    assert(p.db==&d[0] && p.refs==2 && file_count(&f[0])==2);
    assert(got->resv==p.db->resv && !run(in,access,1) && copies[0]==got);
    close_db(got); /* submit now owns the last file ref */
    assert(file_count(&f[2])==1 && file_count(&f[0])==2);
    submit_done(out);
    assert(!file_count(&f[2]));
    PVRDmaBufOpsReleaseWrapper(&d[2]);
    assert(file_count(&f[0])==1 && p.refs==1 && !allocations);

    struct dma_buf *once=malloc(sizeof(*once)); assert(once);
    make_db(once,&f[1],&r[1]);
    close_on_install=1;
    assert(vendor_export(&ei,once,NULL)==10);
    close_on_install=0;
    assert(p.db==&d[0] && p.refs==1 && file_count(&f[0])==1 && !allocations);

    ei.resv=&r[0]; /* matching explicit reservation is permitted */
    assert(vendor_export(&ei,&d[3],&got)==10 && got==&d[3]);
    assert(PMRUnrefPMR(&p)==1 && file_count(&f[0])==2);
    close_db(got); /* final PMR teardown drops its attachment inside release */
    assert(final_detaches==1 && p.refs==0 && !file_count(&f[0]));
    assert(!allocations && !locks_held);
    expected_import=NULL;
    dma_buf_put(&d[4]);
    puts("PASS: import re-export reservation, reference lifetime, fd errors, closing aliases and final detach");
}
static unsigned next_u(unsigned *seed)
{
    *seed=*seed*1664525U+1013904223U;
    return *seed;
}
static void test_flags(void)
{
    struct dma_resv r={0};
    struct file f[2]; struct dma_buf d[2];
    for (int i=0;i<2;i++) make_db(&d[i],&f[i],&r);
    PMR p[3]={{.db=&d[0]},{.db=&d[1]},{.db=&d[0]}};
    PMR *in[4]={&p[0],&p[1],&p[2],&p[0]};
    u32 modes[]={0,1,2,3,UINT32_MAX,0x80000000};
    for (unsigned a=0;a<6;a++) for (unsigned b=0;b<6;b++) {
        u32 access[]={modes[a],modes[b],0,0};
        assert(!run(in,access,4) && out->count==1);
        assert(flags_seen[0]==(modes[a] ? modes[a] : modes[b]));
        assert(file_count(&f[0])==2 && file_count(&f[1])==1);
        submit_done(out);
        assert(file_count(&f[0])==1 && file_count(&f[1])==1);
    }
    vendor_error=-EINTR;
    assert(run(in,modes,4)==-EINTR); check_empty();
    assert(file_count(&f[0])==1 && file_count(&f[1])==1);
    vendor_error=0;
#if HAVE_FENCE_ERROR
    inject_fence_error=-ENOMEM;
    assert(run(in,modes,4)==-ENOMEM && failed_submits==1);
    check_empty();
    assert(file_count(&f[0])==1 && file_count(&f[1])==1 && !g_s30_sync_ctx_list);
    inject_fence_error=0;
    puts("PASS: injected fence -ENOMEM, submit_fail rollback and ownership balance");
#endif
    assert(mtgpu_s30_buffer_sync_create_syncobj(&dev,&ctx,true,
           in,modes,4,checks,&nc,&update_out,&out)==-EBADF);
    assert(mtgpu_s30_physmem_get_dmabuf(&p[0])==NULL);
    assert(!g_s30_sync_ctx_list);
    puts("PASS: alias dedup, 36 access pairs, error cleanup, FD passthrough, unpinned lookup rejected");
}
static void test_random(void)
{
    unsigned seed=271828U;
    struct dma_resv r[12];
    struct file f[16]; struct dma_buf d[16]; PMR p[16];
    PMR *in[MAX]; u32 modes[MAX];
    for (unsigned i=0;i<16;i++) {
        r[i%12].id=i%12; make_db(&d[i],&f[i],&r[i%12]); p[i].db=&d[i];
    }
    for (unsigned i=0;i<MAX;i++) { in[i]=&p[i%16]; modes[i]=i; }
    for (int fail=0;fail<3;fail++) {
        alloc_fail=fail;
        assert(run(in,modes,17)==-ENOMEM); check_empty();
        assert(!allocations);
    }
    for (unsigned t=0;t<10000;t++) {
        u32 n=1+((next_u(&seed)>>8)%17), m=0, expected[MAX]={0};
        struct dma_buf *dbs[MAX]={0};
        int slot[12]; for(int a=0;a<12;a++) slot[a]=-1;
        for (u32 i=0;i<n;i++) {
            unsigned x=(next_u(&seed)>>8)%18;
            in[i]=x<16 ? &p[x] : NULL;
            modes[i]=(next_u(&seed)>>16)%4;
            if (!in[i]) continue;
            unsigned key=in[i]->db->resv->id;
            if (slot[key]<0) {
                slot[key]=m; dbs[m++]=in[i]->db;
            }
            if (!expected[slot[key]]) expected[slot[key]]=modes[i];
        }
        vendor_error=t%5==0 ? -EALREADY : 0;
        int ret=run(in,modes,n);
        assert(ret==(m?vendor_error:0));
        if (!ret && m) {
            assert(out && out->count==m && !nc && update_out);
            for (u32 i=0;i<m;i++) {
                assert(out->dbs[i]==dbs[i] && out->flags[i]==expected[i]);
                assert(file_count(out->dbs[i]->file)==2);
            }
            submit_done(out);
        } else check_empty();
        for (int i=0;i<16;i++) assert(file_count(&f[i])==1);
        assert(!allocations && !g_s30_sync_ctx_list);
    }
    vendor_error=0;
    puts("PASS: three allocation failures and 10,000 deterministic batches (1..17, errors and stale handles)");
}
static struct file concurrent_f[2];
static struct dma_resv concurrent_r[2];
static struct dma_buf concurrent_d[2];
static PMR concurrent_p[2];
static void *worker(void *arg)
{
    (void)arg;
    run_racy=1;
    PMR *in[]={&concurrent_p[0],&concurrent_p[1],&concurrent_p[0]};
    u32 modes[]={0,0,1};
    for(int i=0;i<2000;i++) {
        assert(!run(in,modes,3) && out->count==2);
        assert(copies[0]==&concurrent_d[0] && copies[1]==&concurrent_d[1]);
        assert(flags_seen[0] && !flags_seen[1]); submit_done(out);
    }
    return NULL;
}
static void test_parallel(void)
{
    pthread_t threads[4];
    for(int i=0;i<2;i++) {
        make_db(&concurrent_d[i],&concurrent_f[i],&concurrent_r[i]);
        concurrent_p[i].db=&concurrent_d[i];
    }
    for(int i=0;i<4;i++) assert(pthread_create(&threads[i],NULL,worker,NULL)==0);
    for(int i=0;i<4;i++) assert(pthread_join(threads[i],NULL)==0);
    for(int i=0;i<2;i++) assert(file_count(&concurrent_f[i])==1);
    assert(!g_s30_sync_ctx_list && !allocations);
    puts("PASS: 8,000 concurrent batches across four tasks, reference and context balance");
}
int main(void)
{
    test_flags(); test_random(); test_parallel(); test_exports(); test_reexport();
    puts("PASS: userspace-only V2 guard checks. No GPU or kernel module exercised.");
    return 0;
}
"""

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("source", type=Path)
parser.add_argument("--sanitize", action="store_true")
args = parser.parse_args()
text = args.source.read_text()
guards = text[text.index("struct mtgpu_s30_exp_dmabuf {"):
              text.index("static const struct dma_buf_ops sPVRDmaBufOps = {")]
exports = text[text.index("struct dma_buf *OSDmaBufExport(const struct dma_buf_export_info"):
               text.index("struct dma_buf *OSDmaBufGet(int iFd)")]
with tempfile.TemporaryDirectory(prefix="s30-mock-", dir=Path.cwd()) as d:
    src = Path(d) / "mock.c"
    exe = Path(d) / "mock"
    opt = "#define HAVE_FENCE_ERROR " + str(int("sctx.fence_error" in guards)) + "\n"
    src.write_text(opt + header + guards + exports + tests)
    flags = ["-std=gnu11", "-g", "-Wall", "-Wextra", "-Werror", "-pthread"]
    if args.sanitize:
        flags += ["-O1", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                  "-fno-sanitize-recover=all"]
    else:
        flags += ["-O2"]
    subprocess.run([os.environ.get("CC", "cc"), *flags, str(src), "-o", str(exe)],
                   check=True, env={**os.environ, "TMPDIR": d})
    env = dict(os.environ)
    # Do not load desktop EGL/PipeWire injection into this mock or ASan.
    env.pop("LD_PRELOAD", None)
    subprocess.run([str(exe)], check=True, env=env)
