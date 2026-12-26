"""Isolated end-to-end benchmark with the real Augur CLI and native plan-run. No network."""
import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import time

def save(path, obj):
    path.write_text(json.dumps(obj, indent=2) + '\n', encoding='utf-8')
    return str(path)

def sha(obj):
    return hashlib.sha256(json.dumps(obj, sort_keys=True, separators=(',', ':')).encode()).hexdigest()

def git(*args):
    return subprocess.check_output(['git', *args], cwd=repo, text=True).strip()

def record(name, seconds, **changes):
    code = ('import time,sys; time.sleep(' + str(seconds) + '); ' +
            'print("' + name + '"); print("fixture ' + name + '", file=sys.stderr); ' +
            'assert sum(range(1000)) == 499500')
    identity = hashlib.sha1(('Example/Repo\nfixture.py\n' + name).encode()).hexdigest()[:12]
    return dict(id='t-' + identity, repository='Example/Repo', name=name, file='fixture.py',
                runner='command', command=[sys.executable, '-c', code], kind='assurance',
                domains={'business': ['checkout'], 'program': ['logic']}, anchors=['fixture'],
                origin={'type':'manual', 'ref':''}, runtime=False, always=False, status='active',
                createdAt='2026-01-01T00:00:00.000Z', runs=0, passStreak=0,
                isolation='declared', cost={'cpu':1,'ramMb':128,'gpu':0}, **changes)

def initialize():
    folder = repo / '.augur'
    folder.mkdir(parents=True)
    (repo / 'fixture.py').write_text('# Synthetic runner fixture\n')
    setup = record('setup', .04, role='setup')
    tests = [record(name, sec, requires=[setup['id']]) for name, sec in
             [('render', 1.1), ('golden', 1.3), ('unit', 1.5)]]
    # Different deterministic workloads, including a real assertion after each delay.
    tests[0]['command'][2] += '; assert len([i*i for i in range(4000)]) == 4000'
    tests[1]['command'][2] += '; import json; assert json.loads("[1,2]")==[1,2]'
    tests[2]['command'][2] += '; import unittest; unittest.TestCase().assertEqual(3*7,21)'
    rows = [setup, *tests, record('cleanup', .04, role='cleanup', cleanupOf=setup['id'])]
    (folder / 'tests.jsonl').write_text(''.join(json.dumps(r)+'\n' for r in rows))
    save(folder / 'tests.config.json',dict(version=2, repository='Example/Repo', defaultBus='local',
         runners={'command': {},'vitest': {'command': ['vitest']}}, timeoutMs=5000))
    git('init','-q')
    git('add','.')
    git('-c','user.name=Fixture','-c','user.email=fixture@example.invalid','commit','-qm','fixture')
    head = git('rev-parse','HEAD')
    save(root / 'subject.json',dict(prHeadSha=head, baseSha=head, treeHash=git('rev-parse','HEAD^{tree}')))
    save(root / 'empty.json',[])
    save(root / 'policy.json',dict(schema='revisor.test-policy/1', resources=[], environments=[],
          cost={'default': {'cpu':1,'ramMb':128,'gpu':0,'expectedMs':1500},'max': {'cpu':3}}))
    save(root / 'limits.json',dict(schema='revisor.plan-pool/1',repository='Example/Repo',
         environmentDigest=sha([sys.version,sys.platform]), policyDigest=sha(json.loads((root/'policy.json').read_text())),
         os='linux',arch='x64',cpu=3,ramMb=384,maxParallel=3))

def invoke(args, label, expected=0, stream=False):
    stamp = datetime.datetime.now(datetime.timezone.utc).isoformat()
    start = time.perf_counter()
    with (root / (label+'.err')).open('w') as err:
        p = subprocess.Popen([str(a) for a in args], stdout=subprocess.PIPE, stderr=err,
                             cwd=repo, text=True, env={**os.environ, 'AUGUR_DATA_DIR':str(root/'augur-data')})
        line = p.stdout.readline() if stream else ''
        wait = time.perf_counter()-start
        out = p.stdout.read()
        p.wait(timeout=60)
    wall = time.perf_counter()-start
    (root/(label+'.out')).write_text(line+out)
    with (root/'events.jsonl').open('a') as log:
        log.write(json.dumps(dict(at=stamp, label=label, entry=str(args[0]), exit=p.returncode,
            wall=wall, wait=wait if stream else wall, stderr=label+'.err'))+'\n')
    if p.returncode != expected:
        raise RuntimeError((label, p.returncode, (root/(label+'.err')).read_text()[:300], out[:300]))
    return json.loads(out), wall, wait if stream else wall, json.loads(line) if line else None

def select(name):
    folder = repo/'.augur'
    plan = invoke([*augur,'exec-plan','--repo',repo,'--subject',root/'subject.json',
            '--bundle','domain:checkout','--bundle','domain:logic','--policy',root/'policy.json',
            '--base-ledger',folder/'tests.jsonl','--base-config',folder/'tests.config.json',
            '--changed-anchors',root/'empty.json','--changed-paths',root/'empty.json','--json'],name)[0]
    assert len(plan['requiredTestIds']) == 3 and len(plan['nodes']) == 5
    assert all(len(plan['selectedBy'][i]) == 2 for i in plan['requiredTestIds'])
    save(root/(name+'.json'),plan)
    return plan

def measure(plan, name, index, kind):
    label = f'{index}-{kind}'
    target = root / label
    spec = kind == 'speculative'
    cmd = [binary,'plan-run','--worktree',repo,'--outcomes',target,'--plan',root/(name+'.json')]
    if spec:
        ticket = {k:plan[k] for k in ['repository','subject','planDigest','requiredTestIds']}
        ticket.update(schema='revisor.plan-ticket/1', reviewId='bench',series='isolated',
                      poolDigest=sha(json.loads((root/'limits.json').read_text())),
                      generation=index+1, dependsOn=[], timeoutMs=30000)
        cmd += ['--speculate',root,'--ticket',save(root/(label+'.ticket'),ticket)]
    else:
        cmd += ['--cpu','3','--ram-mb','384','--max-parallel','1' if kind=='serial' else '3']
    result, wall, wait, prediction = invoke(cmd,label,3 if spec else 0,spec)
    summary = result['summary'] if spec else result
    seal, seal_time, _, _ = invoke([*augur,'seal','--repo',repo,'--outcomes',target,
                          '--plan',root/(name+'.json'),'--json'],label+'-seal')
    assert seal['status']=='passed' and all(r['status']=='passed' for r in seal['results'])
    if spec:
        confirmed = invoke([*cmd,'--seal',save(root/(label+'.seal'),seal)],label+'-confirm',0,True)
        assert confirmed[0]['verification']=='passed' and not confirmed[0]['publishable']
        seal_time += confirmed[1]
        assert prediction['prediction']=='continue' and wait<1
    peak = summary['peakParallel']
    assert peak <= (1 if kind=='serial' else 3)
    row = dict(kind=kind,index=index, wait=wait if spec else wall+seal_time,
               wall=wall, seal=seal_time, total=wall+seal_time, peak=peak,
               reservedCpu=peak, reservedRamMb=128*peak,
               decision=prediction, results={r['testId']:r['status'] for r in seal['results']})
    print(json.dumps(row),flush=True)
    return row

if __name__ == '__main__':
    ap=argparse.ArgumentParser()
    ap.add_argument('binary',type=Path)
    ap.add_argument('augur',type=Path)
    ap.add_argument('directory',type=Path)
    ap.add_argument('--rounds',type=int,default=3)
    ap.add_argument('--prepare',action='store_true')
    args=ap.parse_args()
    root=args.directory.resolve()
    repo=root/'fixture'
    binary=args.binary.resolve()
    augur=['node',args.augur.resolve()/'bin/augur.mjs','tests']
    if not repo.exists():
        initialize()
    if args.prepare:
        select('initial')
        sys.exit()
    # Build up three real history samples for the deterministic prediction.
    cold = select('cold')
    for i in range(3):
        measure(cold,'cold',i,'warmup')
    fixed = select('fixed')
    rows=[]
    kinds=['serial','parallel','speculative']
    for i in range(args.rounds):
        for mode in kinds[i%3:]+kinds[:i%3]:
            rows.append(measure(fixed,'fixed',i,mode))
    assert all(row['results']==rows[0]['results'] for row in rows)
    save(root/'measurements.json',rows)
    for mode in kinds:
        values=[r['wait'] for r in rows if r['kind']==mode]
        print(mode,'median',statistics.median(values),'maximum',max(values))
