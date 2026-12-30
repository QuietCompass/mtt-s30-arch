#!/usr/bin/env python3
"""Offline tests of virtual.sh's outer process only. Never start a bus or KWin."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / 'virtual.sh'

STUB = r'''#!/usr/bin/bash
set -eu
case "${0##*/}" in
    mktemp)
        [[ "$*" == '-d /tmp/s30-virtual-XXXXXXXX' ]]
        mkdir "$LAB/private"
        printf '%s\n' "$LAB/private"
        ;;
    env)
        [[ $1 == -i ]] || exit 91
        opts=()
        while [[ $1 != dbus-run-session ]]; do
            opts+=("$1")
            shift
        done
        [[ $2 == -- && $3 == bash && $6 == --inside ]] || exit 92
        # Preserve the actual private environment. Replace only the launched command.
        exec /usr/bin/env "${opts[@]}" /usr/bin/bash -c '
            set -eu
            [[ $HOME == "$1/private/home" && $XDG_RUNTIME_DIR == "$1/private/runtime" ]]
            [[ $DBUS_SYSTEM_BUS_ADDRESS == "unix:path=$1/private/no-system-bus" ]]
            [[ ${GVFS_DISABLE_FUSE-} == 1 && ! -v DISPLAY && ! -v WAYLAND_DISPLAY ]]
            [[ ! -v DBUS_SESSION_BUS_ADDRESS && $XDG_SESSION_TYPE == wayland ]]
            mkdir "$XDG_RUNTIME_DIR/gvfs"
            touch "$XDG_RUNTIME_DIR/gvfs/protected"
            ln -s "$1/outer" "$HOME/link"
            echo "stub session"
            exit "$2"
        ' stub "$LAB" "$SESSION_RC"
        ;;
    awk)
        [[ ${!#} == /proc/self/mountinfo ]]
        printf 'check\n' >> "$LAB/checks"
        case "$MODE" in
            reader-error) exit 2 ;;
            empty) exec /usr/bin/awk "${@:1:$#-1}" /dev/null ;;
            normal|rm-error|rm-retry) exec /usr/bin/awk "$@" ;;
            transient)
                if [[ -e $LAB/retried ]]; then exec /usr/bin/awk "$@"; fi
                touch "$LAB/retried"
                ;;
        esac
        point="$LAB/private/runtime/gvfs"
        if [[ $MODE == top ]]; then point="$LAB/private"; fi
        if [[ $MODE == sibling ]]; then point="$LAB/private-sibling"; fi
        # Same-device bind mount, without performing any real mount.
        printf '1 0 0:1 / / rw - tmpfs test rw\n2 1 0:1 / %s rw - tmpfs test rw\n' "$point" |
            /usr/bin/awk "${@:1:$#-1}" -
        ;;
    rm)
        [[ "$*" == "-rf --one-file-system -- $LAB/private" ]] || exit 93
        echo "rm" >> "$LAB/rms"
        if [[ $MODE == rm-error || ($MODE == rm-retry && ! -e $LAB/once) ]]; then
            touch "$LAB/once"
            echo "mock cleanup error" >&2
            exit 1
        fi
        exec /usr/bin/rm "$@"
        ;;
    sleep) [[ "$1" == .1 ]] ;;
    *) exit 94 ;;
esac
'''


class OuterShell(unittest.TestCase):
    def exercise(self, mode, rc, expected=1):
        with tempfile.TemporaryDirectory(dir=HERE) as name:
            lab = Path(name)
            (lab / 'bin').mkdir()
            (lab / 'outer').mkdir()
            (lab / 'outer/sentinel').touch()
            (lab / 'stub').write_text(STUB)
            (lab / 'stub').chmod(0o700)
            for cmd in ('env', 'awk', 'mktemp', 'rm', 'sleep'):
                (lab / 'bin' / cmd).symlink_to(lab / 'stub')
            out = lab / 'report'
            env = dict(PATH=f"{lab}/bin:/usr/bin", LAB=name, MODE=mode, SESSION_RC=str(rc),
                       XDG_RUNTIME_DIR=str(lab / 'outer'), DISPLAY=':999', WAYLAND_DISPLAY='dummy',
                       DBUS_SESSION_BUS_ADDRESS='unix:path=/absent-test-socket', GVFS_DISABLE_FUSE='0')
            result = subprocess.run(['/usr/bin/bash', str(SCRIPT), str(out), '/usr/bin/false'],
                                    env=env, cwd=lab, capture_output=True, text=True, timeout=8)
            self.assertEqual(result.returncode, rc, result.stderr)
            self.assertEqual((out / 'session.log').read_text(), 'stub session\n')
            log = (out / 'cleanup.log').read_text()
            self.assertIn(f'session_exit={rc}\n', log)
            self.assertTrue((lab / 'outer/sentinel').is_file())
            self.assertEqual(len((lab / 'checks').read_text().splitlines()), expected or 20)
            if expected:
                self.assertIn(f'cleanup=removed attempt={expected}\n', log)
                self.assertFalse((lab / 'private').exists())
            else:
                self.assertIn('cleanup=deferred path=', log)
                self.assertIn('cleanup=deferred path=', result.stderr)
                self.assertTrue((lab / 'private/runtime/gvfs/protected').is_file())
                if mode != 'rm-error':
                    self.assertFalse((lab / 'rms').exists())
            if mode.startswith('rm-'):
                self.assertIn('mock cleanup error', log)
            if mode == 'transient':
                self.assertEqual((lab / 'rms').read_text(), 'rm\n')

    def test_private_environment_and_real_exit_codes(self):
        for rc in (0, 1, 2, 77, 127, 143):
            with self.subTest(rc=rc):
                self.exercise('normal', rc)

    def test_refuse_active_or_unknown_mounts(self):
        for mode in ('top', 'nested', 'empty', 'reader-error'):
            with self.subTest(mode=mode):
                self.exercise(mode, 2, expected=None)

    def test_unrelated_mount_prefix(self):
        self.exercise('sibling', 0)

    def test_wait_for_unmount(self):
        self.exercise('transient', 2, expected=2)

    def test_transient_rm_failure(self):
        self.exercise('rm-retry', 1, expected=2)

    def test_persistent_rm_failure_does_not_change_status(self):
        for rc in (0, 1, 2):
            with self.subTest(rc=rc):
                self.exercise('rm-error', rc, expected=None)


if __name__ == '__main__':
    unittest.main(verbosity=2)
