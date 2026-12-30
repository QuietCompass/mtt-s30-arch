# SPDX-License-Identifier: MIT
"""Exercise cleanup with a local sleep process. No graphics or drivers."""
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile
import unittest

from monitor import BAD, terminate


class WorkerTests(unittest.TestCase):
    def test_guard_errors(self):
        self.assertRegex('mtgpu-s30: syncobj error -110 (in=2 merged=0 skipped=0 live=2)', BAD)
        self.assertRegex('mtgpu-s30: dma_buf_fd failed (-24)', BAD)
        self.assertNotRegex('mtgpu-s30: shared dma_resv merged (in=3 merged=1 live=2)', BAD)

    def test_child_in_another_session(self):
        # Match the threaded Piglit runner. The worker ignores TERM so that KILL
        # must still reach it after the original process group has exited.
        launcher = r"""
import subprocess, sys, threading
def launch():
    subprocess.run([sys.executable, '-B', '-u', '-c',
        'import os, signal, time; signal.signal(signal.SIGTERM,signal.SIG_IGN); '
        'print(os.getpid(),flush=True); time.sleep(15)'],start_new_session=True)
thread = threading.Thread(target=launch)
thread.start()
thread.join()
"""
        with tempfile.TemporaryDirectory() as root:
            with subprocess.Popen([sys.executable, '-B', '-u', '-c', launcher],
                                  cwd=Path(root), stdout=subprocess.PIPE, text=True,
                                  start_new_session=True) as main:
                self.assertTrue(select.select([main.stdout], [], [], 4)[0])
                child = int(main.stdout.readline())
                self.assertEqual(os.getpgid(child), child)
                child_fd = os.pidfd_open(child)
                try:
                    terminate(main)
                    self.assertTrue(select.select([child_fd], [], [], 1)[0],
                                    'detached test survived monitor stop')
                finally:
                    if not select.select([child_fd], [], [], 0)[0]:
                        signal.pidfd_send_signal(child_fd, signal.SIGKILL)
                    os.close(child_fd)
                    if main.poll() is None:
                        main.kill()


if __name__ == '__main__':
    unittest.main()
