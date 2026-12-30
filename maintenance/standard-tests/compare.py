#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare successive runs by upstream case name. Never promote a failing run."""
from collections import Counter
import json
from pathlib import Path
import sys


def read(directory):
    return json.loads((directory/'summary.json').read_text())


def index(directory, step):
    path = directory/(step['name']+'.tsv')
    if not step.get('counts'):
        return {'(stage)':step['status']}
    rows = dict(x.split('\t',1) for x in path.read_text().splitlines())
    if Counter(rows.values()) != step['counts']:
        raise ValueError('invalid case counts in '+str(path))
    return rows


def compare(before, after, result=None):
    old = read(before)
    new = result or read(after)
    if (old['profile'],old['only']) != (new['profile'],new['only']):
        raise ValueError('expected the same profile and suite selection')
    a = {x['name']:x for x in old['steps']}
    b = {x['name']:x for x in new['steps']}
    counts = Counter()
    samples = []
    regressions = 0
    for key in sorted(a.keys() | b.keys()):
        left = index(before,a[key]) if key in a else {}
        right = index(after,b[key]) if key in b else {}
        for case in sorted(left.keys() | right.keys()):
            prev, now = left.get(case,'missing'),right.get(case,'missing')
            if prev == now:
                continue
            counts[f'{prev} -> {now}'] += 1
            if prev == 'pass' and now != 'pass':
                regressions += 1
            if len(samples)<50:
                samples.append([key,case,prev,now])
    summary = {'reference':str(before),'reference_status':old['status'],
               'changed':dict(counts), 'lost_passes':regressions,'examples':samples,
               'same_cts_artifacts':old.get('cts')==new.get('cts'),
               'same_script':old.get('script_sha256')==new.get('script_sha256')}
    if (base := old.get('glmark2_median')) and new.get('glmark2_median'):
        summary['glmark2_delta_percent']=round(100*(new['glmark2_median']/base-1),2)
    return summary


def previous(out,report):
    for dest in sorted(out.parent.glob('*-'+report['profile']),reverse=True):
        if dest >= out or not (dest/'summary.json').is_file():
            continue
        ref=read(dest)
        if ref.get('finished') and not ref.get('stop') and ref.get('only')==report['only']:
            return compare(dest,out,report)


if __name__=='__main__':
    if len(sys.argv)!=3:
        sys.exit('usage: compare.py EARLIER_RESULT_DIR LATER_RESULT_DIR')
    data=compare(Path(sys.argv[1]),Path(sys.argv[2]))
    print(json.dumps(data,indent=2,ensure_ascii=False))
    sys.exit(int(bool(data['lost_passes'])))
