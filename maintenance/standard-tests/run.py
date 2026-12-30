#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run upstream tests on an MTT S30. This program never installs a driver."""
import argparse
from collections import Counter
from compare import previous
import datetime as dt
import fcntl
import hashlib
import itertools
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess as sp
import sys
import time
from monitor import Monitor, StopRun
from profiles import (MANIFESTS, assets, caselist, parse_qpa, piglit, media, igt,
                      unavailable_cts, verified_renderer, gtest_cases)

ROOT = Path(os.environ.get('S30_TOOLS') or Path(__file__).resolve().parents[2]/'work/standard-tests-v1').expanduser().resolve()
OUTPUT = Path(os.environ.get('S30_RESULTS') or ROOT.parent/'standard-test-results').expanduser().resolve()
GL = {'MTT_S30_WAYLAND_GLAPI':'/usr/lib/libglapi_musa.so.0.0.0',
      '__EGL_VENDOR_LIBRARY_FILENAMES':'/usr/share/glvnd/egl_vendor.d/50_mtt_mesa.json'}
bridge = Path('/usr/share/glvnd/egl_vendor.d/40_mtt_mesa.json')
if os.environ.get('S30_STAGED_EGL_JSON'):
    GL = {'__EGL_VENDOR_LIBRARY_FILENAMES': os.environ['S30_STAGED_EGL_JSON']}
elif bridge.is_file():
    GL = {'__EGL_VENDOR_LIBRARY_FILENAMES':str(bridge)}
VK = {'VK_DRIVER_FILES': os.environ.get('S30_STAGED_VK_ICD') or '/usr/share/vulkan/icd.d/musaicdconf.json'}
DEB = ROOT/'std-pkgs/deb/usr'
ARCH = ROOT/'std-pkgs/arch/usr'
LIB = DEB/'lib/x86_64-linux-gnu'
PIG = LIB/'piglit'
STAGED_LD = os.environ.get('S30_STAGED_LD_LIBRARY_PATH', '')
WAFFLE_LD = f'{STAGED_LD}:{LIB}:{PIG}/lib' if STAGED_LD else f'{LIB}:{PIG}/lib'
WAFFLE = dict(LD_LIBRARY_PATH=WAFFLE_LD, PATH=f'{DEB}/bin:/usr/bin',
              PYTHONPATH=str(DEB/'lib/python3/dist-packages'), PIGLIT_SOURCE_DIR=str(PIG))
SELECT = ('igt','va','piglit','cts','bench')
IGT_SMOKE = ('dumb_buffer', 'syncobj_basic')
IGT_FULL = IGT_SMOKE + ('syncobj_wait', 'syncobj_timeline')
# create-clear deliberately allocates dumb buffers until VRAM exhaustion,
# which triggers PhysmemNewRamBackedPMR OOM errors on a shared desktop GPU.
IGT_DUMB_OOM_SUBTESTS = frozenset({'create-clear'})
LIMIT = 4096

def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()

def write(path,obj):
    tmp = path.with_name(path.name+'.tmp')
    tmp.write_text(json.dumps(obj, ensure_ascii=False, indent=2)+'\n')
    tmp.replace(path)

def plain(*args):
    return sp.check_output(args,text=True,timeout=20).strip()

def machine():
    for node in ('card0','renderD128'):
        path = Path('/sys/class/drm')/node/'device'
        if ((path/'vendor').read_text().strip(), (path/'device').read_text().strip(),
                (path/'driver').resolve().name) != ('0x1ed5','0x0102','mtgpu'):
            raise StopRun(f'{node} is not the S30')
    paths = [Path('/usr/lib/mthreads/egl')/x for x in
             ['libEGL_mtt_mesa_guard.so','libEGL_mtgpu_guard.so','libVK_MT_guard.so']]
    paths.extend(map(Path,['/usr/lib/dri/mtgpu_dri.so','/usr/lib/dri/mtgpu_drv_video.so',
                           '/usr/lib/libVK_MT.so',plain('modinfo','-n','mtgpu')]))
    if bridge.is_file():
        paths.extend([bridge, Path('/usr/lib/mthreads/egl/libEGL_s30_wayland.so.0'),
                      Path('/usr/lib/libmusa_mesa_wsi.so'), Path('/usr/lib/libmtgpu_wsi_dmabuf.so')])
    musa_ini = Path('/etc/musa.ini')
    if musa_ini.is_file():
        paths.append(musa_ini)
    return {'kernel':os.uname().release,'boot':Path('/proc/sys/kernel/random/boot_id').read_text().strip(),
            'pci':path.resolve().name,'loaded':Path('/sys/module/mtgpu/srcversion').read_text().strip(),
            'on_disk':plain('modinfo','-F','srcversion','mtgpu'),
            'packages':plain('pacman','-Q','mtgpu-s30-dkms','mtgpu-s30-userland','mesa',
                             'libglvnd','kwin','libva','ffmpeg','vulkan-icd-loader').splitlines(),
            'sha256':{str(p):digest(p) for p in paths}}

def verdict(r):
    states = [step['status'] for step in r['steps']]
    if (r.get('comparison') or {}).get('lost_passes'):
        return 'fail'
    if r.get('new_faults') or r.get('previous_faults') or r.get('initial_service_errors') or 'fail' in states:
        return 'fail'
    if not r.get('finished') or r.get('stop') or not states or 'blocked' in states:
        return 'blocked'
    if any(s != 'pass' for s in states) or any(x.get('counts',{}).get('skip') for x in r['steps']):
        return 'review'
    return 'pass'

class Run:
    def __init__(self,opt,out):
        self.out, self.opt, self.m = out, opt, None
        self.full = opt.profile == 'full'
        self.report = {'profile':opt.profile,'only':opt.only,'steps':[], 'finished':False,
                       'created':dt.datetime.now().astimezone().isoformat(),
                       'script_sha256':{p.name:digest(p) for p in Path(__file__).parent.glob('*.py')}}
        self.env = {k:v for k,v in os.environ.items() if k in
                    ('HOME','USER','LOGNAME','XDG_RUNTIME_DIR','WAYLAND_DISPLAY','DISPLAY',
                     'XAUTHORITY','XDG_SESSION_TYPE','DBUS_SESSION_BUS_ADDRESS')}
        self.env.update(PATH='/usr/bin', LC_ALL='C.UTF-8', PYTHONDONTWRITEBYTECODE='1',
                        XDG_CACHE_HOME=str(out/'cache'))
        staged = {}
        if v := os.environ.get('S30_VIRTUAL_EGL'):
            self.env['__EGL_VENDOR_LIBRARY_DIRS'] = v
            staged['S30_VIRTUAL_EGL'] = v
        if v := os.environ.get('S30_STAGED_EGL_JSON'):
            staged['S30_STAGED_EGL_JSON'] = v
        if v := os.environ.get('S30_STAGED_VK_ICD'):
            staged['S30_STAGED_VK_ICD'] = v
        if v := os.environ.get('S30_STAGED_LIBVA_PATH'):
            self.env['S30_STAGED_LIBVA_PATH'] = v
            staged['S30_STAGED_LIBVA_PATH'] = v
        if v := os.environ.get('S30_STAGED_LD_LIBRARY_PATH'):
            self.env['LD_LIBRARY_PATH'] = v
            staged['S30_STAGED_LD_LIBRARY_PATH'] = v
        if staged:
            self.report['staged_env'] = staged
        self.active = None

    def save(self):
        counts = Counter()
        for step in self.report['steps']:
            for state,count in step.get('counts',{}).items():
                counts[state.casefold()] += count
        self.report['case_counts'] = dict(counts)
        self.report['status'] = verdict(self.report)
        write(self.out/'summary.json', self.report)

    def finish(self, status, rows=None, **extra):
        s = self.active
        if rows is not None:
            with (self.out/(s['name']+'.tsv')).open('w') as f:
                for k,v in sorted(rows.items()):
                    f.write(f'{k}\t{v}\n')
        s.update(status=status,**extra)
        print(s['name'],status,extra.get('counts',''),extra.get('reason',''),flush=True)
        self.active = None
        self.save()

    def cmd(self, name, args, extra=None, cwd=None, limit=120):
        if shutil.disk_usage(self.out).free < 4*1024**3:
            raise StopRun('less than 4 GiB free')
        self.active = {'name':name, 'command':list(map(str,args)), 'status':'running',
                       'cwd':str(cwd or self.out), 'environment':extra or {}}
        self.report['steps'].append(self.active)
        self.save()
        print('>',name,flush=True)
        start = time.monotonic()
        rc = self.m.run(name,args,self.env | (extra or {}),cwd or self.out,limit)
        self.active.update(rc=rc, seconds=round(time.monotonic()-start,3))
        return rc,(self.out/(name+'.log')).read_text(errors='replace')

    def preflight(self):
        if os.geteuid()==0:
            raise StopRun('run as the desktop user')
        if not self.env.get('WAYLAND_DISPLAY'):
            raise StopRun('need a Wayland session')
        self.report['machine'] = host = machine()
        if host['loaded'] != host['on_disk']:
            raise StopRun('running module differs from disk')
        self.m = Monitor(self.out)
        self.report.update(previous_faults=self.m.old, start_cursor=self.m.cursor,
                           initial_service_errors=self.m.before_errors,
                           compositor='KWin virtual 1920x1080')
        self.save()
        if self.full and (self.m.old or self.m.before_errors):
            raise StopRun('GPU fault already logged in this boot. Full load withheld.')
        required = [DEB/'bin/wflinfo']
        if not self.opt.only or self.opt.only == 'va':
            required.extend([ROOT/'va-research/run-va.sh',ROOT/'va-research/build/test/test_va_api'])
        if not self.opt.only or self.opt.only == 'cts':
            required.extend(assets(ROOT,k)[0] for k in MANIFESTS if self.full or MANIFESTS[k][1])
        if not self.opt.only or self.opt.only == 'igt':
            required.extend(ARCH/'lib/igt-gpu-tools'/x for x in (IGT_FULL if self.full else IGT_SMOKE))
        if self.full and (not self.opt.only or self.opt.only == 'bench'):
            required.append(ARCH/'bin/glmark2-es2-wayland')
        if not self.opt.only or self.opt.only == 'piglit':
            required.append(DEB/'bin/piglit')
        if missing := [str(f) for f in required if not os.access(f, os.X_OK)]:
            raise StopRun('missing tools, run prepare.sh first: ' + ', '.join(sorted(set(missing))))
        self.report['tools_sha256']={str(p.relative_to(ROOT)):digest(p) for p in set(required)}
        self.m.start()
        for name, api, env in [('session-gles','gles3',{}), ('s30-gles','gles3',GL), ('s30-gl','gl',GL)]:
            rc,text = self.cmd(name,[DEB/'bin/wflinfo','-p','wayland','-a',api], WAFFLE|env,limit=15)
            renderer = re.search(r'OpenGL renderer string: (.*)',text)
            value = renderer[1].strip() if renderer else ''
            ok = rc==0 and value == 'MTT S30' and 'MOORE THREADS' in text.upper()
            self.finish('pass' if ok else 'fail', renderer=value)
            if env and not ok:
                raise StopRun('cannot confirm hardware GL renderer')
        rc,text = self.cmd('vulkaninfo',['vulkaninfo','--summary'],VK,limit=20)
        hw = ('deviceName' in text and 'MTT S30' in text and '0x1ed5' in text and '0x0102' in text)
        errors = [s for s in text.splitlines() if re.search(r'\bERROR\b|VK_ERROR_|ERROR_SURFACE_',s)]
        self.finish('pass' if not rc and hw and not errors else 'fail', errors=errors)
        if not hw:
            raise StopRun('wrong Vulkan device')

    def kernel(self):
        for name in (IGT_FULL if self.full else IGT_SMOKE):
            exe = ARCH/'lib/igt-gpu-tools'/name
            env = {'LD_LIBRARY_PATH':str(ARCH/'lib')}
            cmd = [exe,'--device','drm:/dev/dri/card0']
            if name == 'dumb_buffer' and not self.full:
                expected = ['create-valid-dumb']
                cmd += ['--run-subtest',expected[0]]
            else:
                all_subtests = sp.check_output([exe,'--list-subtests'],env=self.env|env,
                                               timeout=10,text=True).splitlines()
                if name == 'dumb_buffer' and not getattr(self.opt, 'allow_oom_probe', False):
                    expected = [s for s in all_subtests if s not in IGT_DUMB_OOM_SUBTESTS]
                    cmd += ['--run-subtest', ','.join(expected)]
                else:
                    expected = all_subtests
            rc,text = self.cmd('igt-'+name,cmd,env,limit=600)
            stats,rows=igt(text,rc,expected)
            self.finish(rows=rows,**stats)

    def video(self):
        for mode in ['api-full' if self.full else 'api','avc-base','avc-main','avc-high',
                     'hevc-main','hevc-main10']:
            name='va-'+mode
            dest=self.out/name
            expected = None
            if mode == 'api-full':
                listing = sp.check_output([ROOT/'va-research/build/test/test_va_api',
                                           '--gtest_color=no','--gtest_filter=*','--gtest_list_tests'],
                                          cwd=self.out, env=self.env, text=True, timeout=30)
                (self.out/(name+'.list')).write_text(listing)
                expected = gtest_cases(listing)
            rc,text = self.cmd(name,[ROOT/'va-research/run-va.sh',mode,dest],limit=260)
            if rc in (124,137) or rc > 128:
                raise StopRun(f'VA process timed out or crashed ({rc})')
            if (dest/'result.json').exists():
                stats,rows=media(dest,rc,expected)
                self.finish(rows=rows,**stats)
            else:
                self.finish('blocked',reason='missing VA test results')

    def pig(self):
        profile='gpu' if self.full else 'sanity'
        name='piglit-'+profile
        dest=self.out/name
        rc,_=self.cmd(name,[DEB/'bin/piglit','run','-1','-j','1','-p','wayland',
                       '--timeout','45','-l','verbose',profile,dest], WAFFLE|GL|VK,PIG,
                       86400 if self.full else 180)
        stats,rows=piglit(dest,PIG,profile,rc)
        self.finish(rows=rows,**stats)
        if {'crash','timeout'} & set(rows.values()):
            raise StopRun('Piglit reported a crash or timeout')

    def cts(self):
        for group,(_,smoke) in MANIFESTS.items():
            if not smoke and not self.full:
                continue
            exe,source=assets(ROOT,group)
            self.report.setdefault('cts',{})[group]={'binary':digest(exe),'manifest':digest(source)}
            stream=caselist(ROOT,group,self.full)
            if reason := unavailable_cts(ROOT, group):
                # Preserve the requested coverage and show every unrun case.
                rows = dict.fromkeys(stream, 'blocked')
                self.active = {'name':group+'-0001', 'command':[], 'status':'blocked'}
                self.report['steps'].append(self.active)
                self.finish('blocked', rows=rows, expected=len(rows), counts={'blocked':len(rows)},
                            reason=reason)
                continue
            index=0
            for index,cases in enumerate(itertools.batched(stream,LIMIT),1):
                name=f'{group}-{index:04d}'
                path=self.out/(name+'.txt')
                path.write_text('\n'.join(cases)+'\n')
                qpa=self.out/(name+'.qpa')
                flags=['--deqp-log-filename='+str(qpa),'--deqp-caselist-file='+str(path),
                       '--deqp-log-images=disable','--deqp-log-shader-sources=disable']
                if group in ('gl43','gl43gtf'):
                    # GL 4.3 does not require the GL 4.5 reset entrypoint. This
                    # CTS release calls a null pointer at gl3cTestPackages.cpp:121.
                    # Keep the kernel watcher on and do not waive any test result.
                    flags+=['--deqp-terminate-on-device-lost=disable']
                if group not in ('egl','vk'):
                    flags+=['--deqp-surface-type=window','--deqp-surface-width=256',
                            '--deqp-surface-height=256','--deqp-gl-config-name=rgba8888d24s8ms0']
                rc,text=self.cmd(name,[exe,*flags],VK if group=='vk' else GL, exe.parent,
                                 7200 if self.full else 180)
                stats,rows=parse_qpa(qpa,cases,rc)
                if group!='egl' and not verified_renderer(qpa, group):
                    if stats['status'] != 'fail':
                        stats['status'] = 'blocked'
                    stats['reason'] = 'unverified CTS renderer'
                self.finish(rows=rows,**stats)
                if stats.get('incomplete') or 'FATAL ERROR' in text:
                    raise StopRun('incomplete CTS execution')
            if index == 0:
                raise StopRun('empty CTS manifest for '+group)

    def benchmark(self):
        # Identical resolution and workload between releases. No arbitrary score threshold.
        scores=[]
        for idx in range(3):
            name=f'glmark2-es2-{idx+1}'
            rc,text=self.cmd(name,[ARCH/'bin/glmark2-es2-wayland','--off-screen','--size','800x600',
                             '--data-path',ARCH/'share/glmark2','--results-file',self.out/(name+'.csv')],
                             GL,limit=900)
            m=re.search(r'glmark2[^\n]* Score:\s*(\d+)',text)
            score=int(m[1]) if m else 0
            ok=not rc and 'MTT S30' in text and score>0 and 'Error:' not in text
            self.finish('pass' if ok else 'fail',score=score)
            if ok:
                scores.append(score)
        if len(scores)==3:
            self.report['glmark2_median']=sorted(scores)[1]

    def execute(self):
        try:
            self.preflight()
            for key,fn in [('igt',self.kernel),('va',self.video),('piglit',self.pig),
                           ('cts',self.cts),('bench',self.benchmark)]:
                if self.opt.only and key!=self.opt.only:
                    continue
                if key=='bench' and not self.full:
                    continue
                fn()
            time.sleep(2)
            self.m.verify()
            if self.report['machine'] != machine():
                raise StopRun('driver stack changed during execution')
            self.report['finished']=True
        except (Exception,KeyboardInterrupt) as exc:
            self.report['stop']=f'{type(exc).__name__}: {exc}'
            if self.active:
                self.finish('fail',reason=self.report['stop'])
        finally:
            if self.m:
                try:
                    self.m.close()
                except Exception as exc:
                    self.report['stop']='journal verification failed: '+str(exc)
                self.report['new_faults']=list(self.m.errors.values())
            if self.report['finished']:
                try:
                    self.report['comparison']=previous(self.out,self.report)
                except (ValueError, OSError, KeyError) as exc:
                    self.report['stop']='comparison unavailable: '+str(exc)
            self.save()
        print('Cases:', self.report['case_counts'])
        if diff := self.report.get('comparison'):
            print('Changes:', diff['changed'], 'lost passes:', diff['lost_passes'])
        print(self.report['status'],self.report.get('stop',''),self.out,flush=True)
        return {'pass':0,'fail':1,'review':2,'blocked':2}[self.report['status']]


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('profile',choices=('smoke','full','plan'))
    parser.add_argument('--only',choices=SELECT)
    parser.add_argument('--allow-oom-probe',action='store_true',
                        help='Include VRAM-exhausting IGT dumb_buffer create-clear in full mode')
    args=parser.parse_args()
    if args.profile=='plan':
        for group in MANIFESTS:
            exe,_=assets(ROOT,group)
            print(group, 'smoke',sum(1 for _ in caselist(ROOT,group,False)),
                  'full',sum(1 for _ in caselist(ROOT,group,True)),
                  unavailable_cts(ROOT, group) or ('ready' if os.access(exe,os.X_OK) else 'missing'))
        return 0
    if args.only=='bench' and args.profile!='full':
        parser.error('bench requires full')
    os.umask(0o077)
    if not os.environ.get('S30_VIRTUAL_KWIN_PID'):
        OUTPUT.mkdir(parents=True,exist_ok=True)
        dest = OUTPUT/('virtual-'+dt.datetime.now().strftime('%Y%m%d-%H%M%S-%f'))
        print('Private KWin log', dest/'session.log',flush=True)
        return sp.call(['bash',Path(__file__).with_name('virtual.sh'),dest,
                        sys.executable,'-B',Path(__file__).resolve(),*sys.argv[1:]],
                       env=os.environ|{'S30_TOOLS':str(ROOT),'S30_RESULTS':str(OUTPUT)})
    if not (os.environ.get('WAYLAND_DISPLAY') == 's30-test'
            and os.environ.get('XDG_RUNTIME_DIR','').startswith('/tmp/s30-virtual-')
            and 'DISPLAY' not in os.environ):
        parser.error('private S30 Wayland display required')
    OUTPUT.mkdir(parents=True,exist_ok=True)
    with (Path(os.environ['XDG_RUNTIME_DIR'])/'mtgpu-standard-tests.lock').open('a') as lock:
        try:
            fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
        except BlockingIOError:
            parser.error('another S30 test is active')
        out=OUTPUT/(dt.datetime.now().strftime('%Y%m%d-%H%M%S-%f')+'-'+args.profile)
        out.mkdir(mode=0o700)
        def stop(*_):
            raise KeyboardInterrupt()
        signal.signal(signal.SIGTERM,stop)
        signal.signal(signal.SIGHUP,stop)
        return Run(args,out).execute()

if __name__=='__main__':
    sys.exit(main())
