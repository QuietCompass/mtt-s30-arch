# SPDX-License-Identifier: MIT
"""Pinned upstream profiles. Keep unsupported, waived and missing cases distinct."""
import bz2
from collections import Counter
import gzip
import json
import mmap
from pathlib import Path
import re
import subprocess
import xml.etree.ElementTree as ET

# Only smoke selects subtrees. Full iterates every entry of each listed manifest.
MANIFESTS = {
    'egl':     ('egl-main', r'dEQP-EGL\.(info|functional\.(create_context|client_extensions|choose_config))\.'),
    'gles2':   ('gles2-main', r'dEQP-GLES2\.(info|functional\.(prerequisite|implementation_limits))\.'),
    'gles3':   ('gles3-main', r'dEQP-GLES3\.(info|functional\.(prerequisite|implementation_limits))\.'),
    'gles31':  ('gles31-main', r'dEQP-GLES31\.(info|functional\.shaders\.builtin_var\.compute)\.'),
    'gl43':    ('gl43-main', r'KHR-GL43\.(info|clip_distance)\.'),
    'gl43gtf': ('gl43-gtf-main', None),
    'khr2':    ('gles2-khr-main', None),
    'khr3':    ('gles3-khr-main', None),
    'khr31':   ('gles31-khr-main', None),
    'khr32':   ('gles32-khr-main', r'KHR-GLES32\.info\.'),
    'vk':      ('vk-main', r'dEQP-VK\.(info|api\.smoke|wsi\.wayland\.surface)\.'),
}


def assets(root, name):
    tree = root / 'cts-research'
    native = tree / 'build-wayland'
    lists = tree/'src/external/openglcts/data/gl_cts/data/mustpass'
    api = 'egl' if name == 'egl' else ('gl' if name.startswith('gl43') else 'gles')
    family = 'aosp_mustpass' if name == 'egl' or name.startswith('gles') else 'khronos_mustpass'
    if name == 'vk':
        group = root / 'vk-research/vk-release'
        return group/'deqp-vk', group/'mustpass/vk-main.txt.zst'
    elif name == 'egl':
        exe = native/'modules/egl/deqp-egl'
    elif name.startswith('gles'):
        exe = native / 'modules'/name/('deqp-' + name)
    else:
        exe = native/'external/openglcts/modules/glcts'
    return exe, lists/api/family/'main'/(MANIFESTS[name][0]+'.txt')


def unavailable_cts(root, group):
    """Check the registry and the built program, not just the mustpass file."""
    if group != 'gl43gtf':
        return None
    exe, manifest = assets(root, group)
    registry = root/'cts-research/src/external/openglcts/modules/glcTestPackageRegistry.cpp'
    if not registry.is_file() or not exe.is_file() or not exe.stat().st_size:
        return None
    names = set(re.findall(r'registerPackage\s*\(\s*"([^"]+)"', registry.read_text()))
    if 'KHR-GL43' not in names or 'GTF-GL43' in names:
        return None
    with exe.open('rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as data:
        if data.find(b'KHR-GL43') < 0 or data.find(b'GTF-GL43') >= 0:
            return None
    with manifest.open() as f:
        packages = {line.strip().split('.', 1)[0] for line in f if line.strip()}
    if packages == {'GTF-GL43'}:
        return 'GTF-GL43 absent from glcts registry and executable'
    return None


def verified_renderer(path, group):
    """Only trust session metadata written before the first test."""
    fields = {}
    with path.open(errors='replace') as data:
        for line in data:
            if line.startswith(('#beginSession', '#beginTestCaseResult')):
                break
            match = re.fullmatch(r'#sessionInfo (renderer|deviceName|vendorID|deviceID) (.+)', line.strip())
            if match:
                key, value = match.groups()
                if key in fields:
                    return False
                fields[key] = value.strip('"')
    if group == 'vk':
        return (fields.get('deviceName') == 'MTT S30' and
                fields.get('vendorID', '').lower() == '0x1ed5' and
                fields.get('deviceID', '').lower() in ('0x102', '0x0102'))
    return fields.get('renderer') == 'MTT S30'


def caselist(root, name, full):
    _, path = assets(root, name)
    pattern = MANIFESTS[name][1]
    if not full and not pattern:
        return
    if name != 'vk':
        with path.open() as lines:
            for line in lines:
                if (case := line.strip()) and (full or re.match(pattern,case)):
                    yield case
        return
    # Stream the multi-million-case Vulkan list, including on small systems.
    # Smoke uses grep to avoid loading the Vulkan list in Python.
    command = ['zstd', '-dcq', str(path)]
    with subprocess.Popen(command, stdout=subprocess.PIPE) as stream:
        if full:
            for line in stream.stdout:
                if case := line.strip():
                    yield case.decode('ascii')
        else:
            proc = subprocess.run(['grep', '-E', '^'+pattern], stdin=stream.stdout,
                                  check=True, capture_output=True, env={'LC_ALL':'C','PATH':'/usr/bin'})
            yield from proc.stdout.decode('ascii').splitlines()
        if stream.wait() != 0:
            raise RuntimeError(f'cannot read {path}')


def classify(rows, expected, rc=0):
    counts = Counter(rows.values())
    n = len(rows)
    if not n:
        status = 'blocked'
    elif any(k not in ('pass','skip') for k in counts) or rc not in (0,77):
        status = 'fail'
    elif n != expected or not counts['pass'] or rc == 77:
        status = 'blocked'
    else:
        status = 'pass'
    return dict(status=status, expected=expected, counts=dict(counts))


def parse_qpa(path, cases, rc):
    current = result = None
    ended = False
    rows = {}
    with path.open(errors='replace') as data:
        for line in data:
            if line.startswith('#beginTestCaseResult '):
                current = line.strip().split(maxsplit=1)[1]
                result = None
            elif line.lstrip().startswith('<Result '):
                if m := re.search(r'StatusCode="([^"]+)"', line):
                    result = m[1]
            elif line.startswith('#endTestCaseResult') and current:
                if current in rows:
                    raise ValueError('duplicate QPA result: ' + current)
                rows[current] = {'Pass':'pass','NotSupported':'skip'}.get(result, result or 'invalid')
                current = None
            elif line.strip() == '#endSession':
                ended = True
    stats = classify(rows, len(cases), rc)
    mismatch = set(cases).symmetric_difference(rows)
    if not ended or mismatch or len(rows) != len(cases):
        stats.update(status='fail', incomplete=True, mismatched=sorted(mismatch)[:10])
    return stats, rows


def piglit(result_dir, sources, profile, rc):
    with bz2.open(result_dir/'results.json.bz2') as data:
        raw = json.load(data)['tests']
    rows = {k:v['result'] for k,v in raw.items()}
    profiles = ('quick_gl', 'quick_shader') if profile == 'gpu' else (profile,)
    expected = set()
    for name in profiles:
        with gzip.open(sources/'tests'/(name+'.xml.gz')) as data:
            root = ET.parse(data).getroot()
        entries = {test.attrib['name'] for test in root.iter('Test')}
        if len(entries) != int(root.attrib['count']) or entries & expected:
            raise ValueError('invalid or duplicate Piglit manifest entries in ' + name)
        expected.update(entries)
    stats = classify(rows, len(expected), rc)
    if diff := expected.symmetric_difference(rows):
        stats.update(status='fail', incomplete=True, mismatched=sorted(diff)[:10])
    missing = [key for key, test in raw.items() if 'Test executable not found' in (test.get('out') or '')]
    if missing:
        stats.update(status='fail' if stats['status']=='fail' else 'blocked', missing_executables=missing)
    return stats, rows


def igt(log, rc, expected):
    cases = re.findall(r'^Subtest (.+?): ([A-Z]+)\b', log, re.M)
    rows = {k:{'SUCCESS':'pass','SKIP':'skip'}.get(v,v) for k,v in cases}
    stats = classify(rows, len(expected), rc)
    if set(rows) != set(expected) or 'Opened device: /dev/dri/card0' not in log:
        stats.update(status='blocked' if not rows else 'fail', incomplete=True)
    return stats, rows


def gtest_cases(listing):
    suite = None
    expected = set()
    for line in listing.splitlines():
        item = line.split('#', 1)[0].strip()
        if not item:
            continue
        if not line[0].isspace() and item.endswith('.'):
            suite = item
        elif line[0].isspace() and suite:
            if suite + item in expected:
                raise ValueError('duplicate GoogleTest case: ' + suite + item)
            expected.add(suite + item)
        else:
            raise ValueError('unrecognized GoogleTest listing: ' + line)
    if not expected:
        raise ValueError('empty GoogleTest listing')
    return expected


def media(directory, rc, expected=None):
    data = json.loads((directory/'result.json').read_text())
    if 'vector' in data:
        rows = {data['vector']:'pass' if data['pass'] else 'fail'}
        return classify(rows, 1, rc), rows
    root = ET.parse(directory/'gtest.xml')
    rows = {}
    for case in root.iter('testcase'):
        name = case.get('classname') + '.' + case.get('name')
        state = 'pass'
        if (case.find('skipped') is not None or case.get('status') == 'notrun'
                or case.get('skipped') in ('1','true') or case.find(".//property[@name='skipped']") is not None):
            state = 'skip'
        if case.find('failure') is not None or case.find('error') is not None:
            state = 'fail'
        rows[name] = state
    stats = classify(rows, data['tests'], rc)
    if not data['pass'] or list(rows.values()).count('pass') != data['passed']:
        stats.update(status='fail')
    if expected is not None:
        stats['expected'] = len(expected)
        if diff := expected.symmetric_difference(rows):
            stats.update(status='fail', incomplete=True, mismatched=sorted(diff)[:10])
    return stats, rows
