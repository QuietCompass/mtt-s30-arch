"""Read saved GoogleTest or Fluster results. Never launch a decoder."""
import json
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET

mode, directory = sys.argv[1:]
out = Path(directory)
rc = int((out / 'exit-code').read_text())
log = (out / 'run.log').read_text(errors='replace')
report = {'mode': mode, 'exit_code': rc, 'pass': False}
if mode.startswith('api'):
    if (out / 'gtest.xml').exists():
        xml = ET.parse(out / 'gtest.xml').getroot()
        cases = xml.findall('.//testcase')
        skipped = [c for c in cases if c.find('skipped') is not None or c.get('status') == 'notrun'
                   or c.get('skipped') in ('1','true')
                   or c.find(".//property[@name='skipped']") is not None]
        count = max(len(skipped), len(re.findall(r'^\[ SKIPPED \]', log, re.M)))
        failed = sum(c.find('failure') is not None or c.find('error') is not None for c in cases)
        passed = len(cases) - count - failed
        report.update(tests=len(cases), passed=passed, failed=failed, skipped=count)
        report['pass'] = rc == 0 and passed > 0 and failed == 0
else:
    v = json.loads((out / 'vector.json').read_text())
    matches = re.findall(r'^MD5=([a-fA-F0-9]{32})\s*$', log, re.M)
    command = json.loads((out / 'command.json').read_text()) if (out / 'command.json').exists() else []
    strict = ('-hwaccel_device' in command and command[command.index('-hwaccel_device')+1] == '/dev/dri/renderD128'
              and '-hwaccel_output_format' in command and command[command.index('-hwaccel_output_format')+1] == 'vaapi'
              and '-filter' in command and command[command.index('-filter')+1].startswith('hwdownload,'))
    report.update(suite=v['suite'], vector=v['name'], profile=v['profile'], expected=v['result'],
                  observed=matches, strict_vaapi=bool(strict), fluster_success='Ran 1/1 tests successfully' in log)
    report['pass'] = rc == 0 and strict and report['fluster_success'] and matches == [v['result']]
print(json.dumps(report))
(out / 'result.json').write_text(json.dumps(report, indent=2) + '\n')
sys.exit(rc if rc else int(not report['pass']))
