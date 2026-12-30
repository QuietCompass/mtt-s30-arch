# SPDX-License-Identifier: MIT
"""Stop a serial, unprivileged graphics run on fresh kernel faults."""
from contextlib import ExitStack
import datetime as dt
import json
import os
from pathlib import Path
import re
import select
import signal
import subprocess as sp
import threading
import time

BAD = re.compile(r'\bmtgpu\b.*(?:\(Error\):|RGXDerivePTEProt|meta hang|page\s*fault|fw_panic|reboot fw|'
                 r'wait terminated cmd response failed|lock dma buffers.*failed|'
                 r'buffer sync failed|gpu reset|gpu hang|syncobj.*(?:failed|error)|dma_buf_fd failed|'
                 r'\bxid\b|firmware.*(?:panic|hang)|fw state:.*(?:fault|hang|dead))', re.I)
JOURNAL = ['journalctl', '-q', '-k', '-b', '--no-pager', '-o', 'json', '--output-fields=MESSAGE']
STATUS = Path('/proc/driver/musa/gpu00/status')


def matched(line):
    obj = json.loads(line)
    message = obj.get('MESSAGE')
    if isinstance(message, str) and BAD.search(message):
        when = int(obj['__REALTIME_TIMESTAMP']) / 1e6
        return {'at': dt.datetime.fromtimestamp(when).astimezone().isoformat(),
                'message': message, 'cursor': obj['__CURSOR']}


def journal(*args):
    return sp.check_output(JOURNAL + list(args), timeout=15).splitlines()


def health():
    text = STATUS.read_text()
    return (all(re.search(rf'{key} Status:\s*OK\b', text) for key in ('Driver', 'Firmware'))
            and not re.search(r'(?:HWR|FWF|CRR|SLR) Event Count:\s*[1-9]', text)), text


def service_errors(text):
    m = re.search(r'Ser(?:c|v)er Errors:\s*(\d+)',text)
    return int(m[1]) if m else None


class StopRun(RuntimeError):
    pass


def detached_workers(leader, stack):
    """Piglit starts each test in a separate session. Pin only our descendants."""
    pending, seen, workers = [leader], {leader}, []
    while pending:
        parent = pending.pop()
        # Children belong to the thread that called fork(), including pool workers.
        for path in (Path('/proc') / str(parent) / 'task').glob('*/children'):
            try:
                children = path.read_text().split()
            except (FileNotFoundError, ProcessLookupError):
                continue
            for child in map(int, children):
                if child in seen:
                    continue
                try:
                    fd = os.pidfd_open(child)
                    stack.callback(os.close, fd)
                    fields = (Path('/proc')/str(child)/'stat').read_text().rsplit(')', 1)[1].split()
                except (FileNotFoundError, ProcessLookupError):
                    continue
                if int(fields[1]) != parent:
                    continue
                seen.add(child)
                pending.append(child)
                if int(fields[2]) != leader:
                    workers.append(fd)
    return workers


def terminate(p):
    with ExitStack() as stack:
        problems = []
        try:
            workers = detached_workers(p.pid, stack)
        except OSError as exc:
            # Still terminate the main group if /proc or pidfds are unavailable.
            workers = []
            problems.append(str(exc))
        for sig in (signal.SIGTERM, signal.SIGKILL):
            try:
                os.killpg(p.pid, sig)
            except ProcessLookupError:
                pass
            for fd in workers:
                try:
                    signal.pidfd_send_signal(fd, sig)
                except ProcessLookupError:
                    pass
                except OSError as exc:
                    problems.append(str(exc))
            try:
                p.wait(timeout=2)
            except sp.TimeoutExpired:
                continue
            if sig == signal.SIGTERM:
                time.sleep(.15)
        if p.poll() is None:
            raise StopRun('unresponsive test process')
        deadline = time.monotonic() + 2
        for fd in workers:
            poller = select.poll()
            poller.register(fd, select.POLLIN)
            if not poller.poll(max(0, int((deadline-time.monotonic())*1000))):
                problems.append('unresponsive detached test process')
                break
        if problems:
            raise StopRun('incomplete process cleanup: ' + '; '.join(problems))


def kwin_processes():
    """Watch our compositor and the active desktop, ignore other nested labs."""
    result = set()
    own = os.environ.get("S30_VIRTUAL_KWIN_PID")
    for pid in sp.run(['pgrep','-u',str(os.getuid()),'-x','kwin_wayland'],
                      stdout=sp.PIPE, timeout=4, text=True).stdout.splitlines():
        path = Path('/proc') / pid
        try:
            cmd = (path / 'cmdline').read_bytes().split(b'\0')
            if pid != own and b'--virtual' in cmd:
                continue
            start = (path / 'stat').read_text().rsplit(')',1)[1].split()[19]
            result.add((pid, start))
        except (FileNotFoundError, ProcessLookupError):
            continue
    if own and own not in {pid for pid,_ in result}:
        raise StopRun("isolated KWin is no longer running")
    return result


class Monitor:
    def __init__(self, dest):
        self.dest = dest
        self.alert = threading.Event()
        self.errors = {}
        self.reader_error = ''
        self.process = None
        self.kw = kwin_processes()
        baseline = journal()
        if not baseline:
            raise StopRun('kernel journal unavailable')
        self.cursor = json.loads(baseline[-1])['__CURSOR']
        self.old = [e for x in baseline if (e := matched(x))]
        ok, text = health()
        (dest/'before.txt').write_text(text)
        self.before_errors=service_errors(text)
        if not ok:
            raise StopRun('device health check failed')

    def _check(self, line):
        event = matched(line)
        if event:
            self.errors[event['cursor']] = event
            self.alert.set()

    def _read(self):
        try:
            for line in self.process.stdout:
                self._check(line)
        except Exception as exc:
            self.reader_error = str(exc)
        finally:
            self.alert.set()

    def start(self):
        self.process = sp.Popen(JOURNAL + ['--after-cursor', self.cursor, '--follow', '--no-tail'],
                                stdout=sp.PIPE)
        self.thread = threading.Thread(target=self._read, daemon=True)
        self.thread.start()
        time.sleep(.15)
        self.check()

    def check(self):
        if self.errors:
            raise StopRun('new kernel GPU fault')
        if self.alert.is_set() or self.process.poll() is not None:
            raise StopRun('kernel monitor lost ' + self.reader_error)

    def verify(self):
        self.check()
        ok, text = health()
        (self.dest/'after.txt').write_text(text)
        if not ok or service_errors(text) != self.before_errors:
            raise StopRun('driver or firmware health changed')
        # A second session may start while running. Guard the identities
        # present at launch, including our private KWin and the desktop.
        if missing := self.kw - kwin_processes():
            raise StopRun(f'KWin exited or restarted: {sorted(missing)}')

    def close(self):
        if self.process is not None:
            self.process.terminate()
            self.process.wait(timeout=3)
            self.thread.join(timeout=2)
            self.process.stdout.close()
        for entry in journal('--after-cursor', self.cursor):
            self._check(entry)
        (self.dest/'after.txt').write_text(health()[1])

    def run(self, name, args, env, cwd, limit):
        self.verify()
        start = time.monotonic()
        with (self.dest / (name + '.log')).open('wb') as out:
            p = sp.Popen(args, stdin=sp.DEVNULL, stdout=out, stderr=sp.STDOUT,
                         env=env, cwd=cwd, start_new_session=True)
            try:
                last_check = start
                while p.poll() is None:
                    self.alert.wait(.12)
                    self.check()
                    if time.monotonic() - start > limit:
                        raise StopRun(f'timeout after {limit}s')
                    if time.monotonic() - last_check > 3:
                        self.verify()
                        last_check = time.monotonic()
            except BaseException:
                terminate(p)
                raise
        self.verify()
        if p.returncode < 0:
            raise StopRun(f'test died from signal {-p.returncode}')
        return p.returncode
