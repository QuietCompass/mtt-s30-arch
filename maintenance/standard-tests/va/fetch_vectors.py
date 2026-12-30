"""Prepare a small selection of unmodified ITU conformance vectors for Fluster."""
from hashlib import md5, sha256
from pathlib import Path
from zipfile import ZipFile
import json
import subprocess
import sys

ROOT = Path(__file__).resolve().parent
FLUSTER = ROOT / 'fluster-4deabd8d4c7dbce0d02c0995bda4597211c1b8aa'
CASES = {
    'avc-base': ('h.264/JVT-AVC_V1', 'BASQP1_Sony_C', 'f7cdbfaee43ff2e88b78d0b41ddcde83ac5148867e7b7df1759d97e0294f6c19'),
    'avc-main': ('h.264/JVT-AVC_V1', 'CABA2_SVA_B', '68c700914c0926b5dcb75ef3fe601a3434c1de3af6c4906a3573baf9998752db'),
    'avc-high': ('h.264/JVT-FR-EXT', 'HCAFR1_HHI_C', 'd0d83d03aef6065715c0f91d1b31a6c445c1d4ae58aac2505f856a1a54962f94'),
    'hevc-main': ('h.265/JCT-VC-HEVC_V1', 'AMP_A_Samsung_7', '3b8c7e4f77759351893470d87cd5c8252146ae19523786510914a9e8d5c7e340'),
    'hevc-main10': ('h.265/JCT-VC-HEVC_V1', 'DBLK_A_MAIN10_VIXS_4', 'd86ec87f98fccbcec3758954a7cf430e8af8cf021d347dfbbed2f1d5dbb00f25'),
}


def verify(mode, prepare=False):
    source, name, sha = CASES[mode]
    suite = json.loads((FLUSTER / 'test_suites' / (source + '.json')).read_text())
    vector = next(v for v in suite['test_vectors'] if v['name'] == name)
    url = vector['source']
    folder = ROOT / 'resources' / suite['name'] / name
    archive = folder / (name + '.zip')
    if prepare and not archive.exists():
        folder.mkdir(parents=True, exist_ok=True)
        if not url.startswith('https://www.itu.int/'):
            raise ValueError(url)
        tmp = archive.with_suffix('.part')
        subprocess.run(['curl', '-fsSL', '--proto', '=https', '--proto-redir', '=https',
                        '--max-filesize', '2000000', '--max-time', '90', url, '-o', str(tmp)], check=True)
        if sha256(tmp.read_bytes()).hexdigest() != sha:
            raise ValueError(f'{url}: archive identity changed')
        tmp.replace(archive)
    raw = archive.read_bytes()
    if sha256(raw).hexdigest() != sha or md5(raw).hexdigest() != vector['source_checksum']:
        raise ValueError(f'{archive}: archive checksum mismatch')
    target = folder / vector['input_file']
    if not target.resolve().is_relative_to(folder.resolve()):
        raise ValueError(target)
    with ZipFile(archive) as z:
        if suite['codec'] == 'H.264':
            ref = md5(z.read(next(n for n in z.namelist() if n.endswith('.yuv')))).hexdigest()
        else:
            ref = z.read(next(n for n in z.namelist() if n.endswith('.md5'))).split()[0].decode()
        if ref != vector['result']:
            raise ValueError(f'{name}: mismatch between ITU reference and Fluster')
        contents = z.read(vector['input_file'])
    if prepare and not target.exists():
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(contents)
    if target.read_bytes() != contents:
        raise ValueError(f'{target}: extracted stream mismatch')
    return dict(vector, mode=mode, suite=suite['name'], codec=suite['codec'], archive_sha256=sha,
                input_sha256=sha256(contents).hexdigest(), itu_reference_md5=ref)


if __name__ == '__main__':
    if len(sys.argv) == 1:
        for mode in CASES:
            print(json.dumps(verify(mode, prepare=True)))
    else:
        print(json.dumps(verify(sys.argv[1]), indent=2))
