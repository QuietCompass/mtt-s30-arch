# SPDX-License-Identifier: MIT
"""Offline coverage and identity checks. No EGL, Vulkan, VA or DRM calls."""
import bz2
import gzip
import json
from pathlib import Path
from types import SimpleNamespace
import tempfile
import unittest
from unittest.mock import patch

from profiles import assets, gtest_cases, media, piglit, unavailable_cts, verified_renderer
from run import Run, verdict


class Tests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def test_gtf_absence_needs_registry_binary_and_manifest(self):
        exe, manifest = assets(self.root, 'gl43gtf')
        registry = self.root/'cts-research/src/external/openglcts/modules/glcTestPackageRegistry.cpp'
        for path in (registry, exe, manifest):
            path.parent.mkdir(parents=True, exist_ok=True)
        manifest.write_text('GTF-GL43.example\n')
        exe.write_bytes(b'KHR-GL43\0')
        self.assertIsNone(unavailable_cts(self.root, 'gl43gtf'))
        registry.write_text('r->registerPackage("KHR-GL43", createKHR);')
        self.assertTrue(unavailable_cts(self.root, 'gl43gtf'))
        self.assertIsNone(unavailable_cts(self.root, 'gl43'))
        exe.write_bytes(b'KHR-GL43\0GTF-GL43\0')
        self.assertIsNone(unavailable_cts(self.root, 'gl43gtf'))
        exe.write_bytes(b'KHR-GL43\0')
        registry.write_text('r->registerPackage("KHR-GL43", a);r->registerPackage("GTF-GL43", b);')
        self.assertIsNone(unavailable_cts(self.root, 'gl43gtf'))

    def test_blocked_gtf_does_not_prevent_later_batches(self):
        exe, manifest = assets(self.root, 'gl43gtf')
        _, second = assets(self.root, 'khr2')
        registry = self.root/'cts-research/src/external/openglcts/modules/glcTestPackageRegistry.cpp'
        for path in (registry, exe, manifest, second):
            path.parent.mkdir(parents=True, exist_ok=True)
        manifest.write_text('GTF-GL43.x\nGTF-GL43.y\n')
        second.write_text('KHR-GLES2.example\n')
        registry.write_text('r->registerPackage("KHR-GL43", createKHR);')
        exe.write_bytes(b'KHR-GL43\0')
        r = Run(SimpleNamespace(profile='full', only='cts'), self.root)

        def fake_cmd(name, *args):
            self.assertEqual(name, 'khr2-0001')
            r.active = {'name': name, 'status': 'running'}
            r.report['steps'].append(r.active)
            (self.root/(name+'.qpa')).write_text('#sessionInfo renderer "MTT S30"\n#beginSession\n'
                '#beginTestCaseResult KHR-GLES2.example\n<Result StatusCode="Pass"/>\n'
                '#endTestCaseResult\n#endSession\n')
            return 0, ''

        groups = {'gl43gtf': ('unused', None), 'khr2': ('unused', None)}
        with patch('run.ROOT', self.root), patch('run.MANIFESTS', groups), patch.object(r, 'cmd', fake_cmd):
            r.cts()
        self.assertEqual([s['status'] for s in r.report['steps']], ['blocked', 'pass'])
        self.assertEqual(r.report['case_counts'], {'blocked':2, 'pass':1})
        self.assertEqual(verdict(r.report | {'finished':True}), 'blocked')
        self.assertIn('GTF-GL43.y\tblocked', (self.root/'gl43gtf-0001.tsv').read_text())

    def test_only_session_renderer_is_evidence(self):
        path = self.root/'batch.qpa'
        path.write_text('#sessionInfo renderer "llvmpipe"\n#beginSession\n#sessionInfo renderer "MTT S30"\n')
        self.assertFalse(verified_renderer(path, 'gl43'))
        path.write_text('#sessionInfo renderer "MTT S30"\n#beginSession\n#beginTestCaseResult KHR-GL43.foo\n')
        self.assertTrue(verified_renderer(path, 'gl43'))
        path.write_text('#sessionInfo vendorID 0x1ed5\n#sessionInfo deviceID 0x102\n#sessionInfo deviceName MTT S30\n')
        self.assertTrue(verified_renderer(path, 'vk'))
        self.assertFalse(verified_renderer(path, 'gles2'))

    def test_google_missing_case(self):
        expected = gtest_cases('Group/Case.\n  Example/0  # GetParam() = 12\n  Example/1\n')
        self.assertEqual(expected, {'Group/Case.Example/0','Group/Case.Example/1'})
        (self.root/'result.json').write_text(json.dumps({'pass':True,'passed':1,'tests':1}))
        (self.root/'gtest.xml').write_text('<testsuite><testcase classname="Group/Case" name="Example/0"/></testsuite>')
        stats, _ = media(self.root, 0, expected)
        self.assertEqual(stats['status'], 'fail')
        self.assertTrue(stats['incomplete'])
        self.assertEqual(stats['expected'], 2)

    def test_piglit_equal_counts_wrong_cases(self):
        (self.root/'tests').mkdir()
        for group in ('quick_gl', 'quick_shader'):
            with gzip.open(self.root/'tests'/(group+'.xml.gz'), 'wt') as xml:
                xml.write(f'<PiglitTestList count="1"><Test name="{group}"/></PiglitTestList>')
        samples = {
            'pass': {'quick_gl': {'result':'pass'}, 'quick_shader': {'result':'pass'}},
            'fail': {'another': {'result':'pass'}, 'quick_shader': {'result':'pass'}},
            'blocked': {'quick_gl': {'result':'skip', 'out':'Test executable not found.\n'},
                        'quick_shader': {'result':'pass'}},
        }
        for state, tests in samples.items():
            with bz2.open(self.root/'results.json.bz2', 'wt') as f:
                json.dump({'tests': tests}, f)
            stats, _ = piglit(self.root, self.root, 'gpu', 0)
            self.assertEqual(stats['status'], state)

    def test_full_dumb_buffer_skips_oom_probe_by_default(self):
        all_subs = 'invalid-bpp\ncreate-valid-dumb\nmap-valid\nmap-uaf\nmap-invalid-size\ncreate-clear\n'
        for allow_oom in (False, True):
            r = Run(SimpleNamespace(profile='full', only='igt', allow_oom_probe=allow_oom), self.root)
            seen = []

            def fake_cmd(name, args, *rest, **kw):
                seen.append((name, list(map(str, args))))
                r.active = {'name': name, 'status': 'running'}
                r.report['steps'].append(r.active)
                lines = ['Opened device: /dev/dri/card0']
                subs = all_subs.splitlines() if allow_oom else [s for s in all_subs.splitlines() if s != 'create-clear']
                lines.extend(f'Subtest {s}: SUCCESS (0.001s)' for s in subs)
                return 0, '\n'.join(lines) + '\n'

            with patch('run.IGT_FULL', ('dumb_buffer',)), \
                 patch('run.sp.check_output', return_value=all_subs), \
                 patch.object(r, 'cmd', fake_cmd):
                r.kernel()
            self.assertEqual(len(seen), 1)
            _, args = seen[0]
            if allow_oom:
                self.assertNotIn('--run-subtest', args)
                self.assertEqual(r.report['case_counts'], {'pass': 6})
            else:
                self.assertIn('--run-subtest', args)
                sub_arg = args[args.index('--run-subtest') + 1]
                self.assertNotIn('create-clear', sub_arg.split(','))
                self.assertEqual(r.report['case_counts'], {'pass': 5})


if __name__ == '__main__':
    unittest.main()
