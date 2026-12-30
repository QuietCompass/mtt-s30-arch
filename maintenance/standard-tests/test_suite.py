# SPDX-License-Identifier: MIT
"""Offline tests for the runner and its failure paths. No DRM device required."""
import json
from pathlib import Path
import os
import subprocess
import tempfile
import threading
import time
import unittest
from unittest.mock import Mock

from compare import compare
from monitor import BAD, Monitor, StopRun, service_errors
from profiles import classify, parse_qpa, igt
from run import verdict


class Tests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.d = Path(temp.name)

    def test_fault_classifier(self):
        for msg in ('watchdog: meta hang!', 'GPU Page fault.', 'MMU pagefault! mmuCtx 30',
                    'FW_PANIC:false', 'reboot fw successfully!', 'Gfx page fault',
                    'wait terminated cmd response failed!', 'lock dma buffers for buffer sync failed(-114)'):
            self.assertRegex('MTGPU: '+msg, BAD)
        self.assertNotRegex('mtgpu: force destroy app memory context', BAD)
        self.assertNotRegex('unrelated process page fault', BAD)

    def test_musa_page_table(self):
        self.assertRegex("MTGPU:(Error): 1073: RGXDerivePTEProt8: neither read nor write", BAD)
        self.assertRegex("MTGPU:(Error): 1033: unexpected service error", BAD)
        self.assertEqual(service_errors("Sercer Errors:   12"), 12)
        self.assertEqual(service_errors("Server Errors:   0"), 0)
        self.assertIsNone(service_errors("Driver Status: OK"))

    def test_all_skip_or_empty_is_not_pass(self):
        for rows in ({},{'a':'skip'}):
            self.assertEqual(classify(rows,len(rows))['status'],'blocked')
        self.assertEqual(classify({'a':'pass'},2)['status'],'blocked')

    def test_qpa(self):
        qpa=self.d/'test.qpa'
        text='#beginTestCaseResult example\n <Result StatusCode="Pass">Pass</Result>\n#endTestCaseResult\n'
        qpa.write_text(text+'#endSession\n')
        self.assertEqual(parse_qpa(qpa,['example'],0)[0]['status'],'pass')
        self.assertTrue(parse_qpa(qpa,['wrong'],0)[0]['incomplete'])
        qpa.write_text(text)
        self.assertTrue(parse_qpa(qpa,['example'],0)[0]['incomplete'])
        qpa.write_text(text.replace('Pass','Fail')+'#endSession\n')
        self.assertEqual(parse_qpa(qpa,['example'],0)[0]['status'],'fail')
        qpa.write_text(text+text+'#endSession\n')
        with self.assertRaises(ValueError):
            parse_qpa(qpa,['example'],0)

    def test_igt(self):
        log='Opened device: /dev/dri/card0\nSubtest a: SKIP (0.0s)\n'
        self.assertEqual(igt(log,77,['a'])[0]['status'],'blocked')
        self.assertEqual(igt(log.replace('SKIP','SUCCESS'),0,['a'])[0]['status'],'pass')
        self.assertEqual(igt(log.replace('card0','card1'),0,['a'])[0]['status'],'fail')

    def test_verdict(self):
        report={'steps':[{'status':'pass'}], 'finished':True}
        self.assertEqual(verdict(report),'pass')
        for change in ({'new_faults':['reset']},{'previous_faults':['reset']},
                       {'comparison':{'lost_passes':1}}):
            self.assertEqual(verdict(report|change),'fail')
        self.assertEqual(verdict(report|{'finished':False}),'blocked')
        self.assertEqual(verdict(report|{'steps':[{'status':'pass','counts':{'skip':1}}]}),'review')

    def test_compare_lost_pass(self):
        for name,case,status in [('a','test1','pass'),('b','test1','skip'),('c','test2','pass')]:
            base=self.d/name
            base.mkdir()
            (base/'summary.json').write_text(json.dumps({'profile':'smoke','only':None, 'status':'fail',
                'steps':[{'name':'cts','counts':{status:1},'status':status}]}))
            (base/'cts.tsv').write_text(f'{case}\t{status}\n')
        for name in ['b','c']:
            self.assertEqual(compare(self.d/'a',self.d/name)['lost_passes'],1)
        self.assertEqual(compare(self.d/'a',self.d/'a')['lost_passes'],0)

    def test_terminate_on_injected_fault(self):
        m=Monitor.__new__(Monitor)
        m.dest=self.d
        m.errors={}
        m.process=Mock()
        m.process.poll.return_value=None
        m.alert=threading.Event()
        m.verify=Mock()
        line=json.dumps({'MESSAGE':'mtgpu: reboot fw successfully!', '__REALTIME_TIMESTAMP':'1',
                         '__CURSOR':'fake-cursor'})
        t=threading.Timer(.2,m._check,args=[line])
        t.start()
        self.addCleanup(t.cancel)
        start=time.monotonic()
        with self.assertRaisesRegex(StopRun,'new kernel GPU fault'):
            m.run('test',['sleep','6'],os.environ,self.d,3)
        self.assertLess(time.monotonic()-start,3)


if __name__=='__main__':
    unittest.main()
