"""Exercise the built plan-run entry on a disposable Linux CI checkout. No network."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

binary = str(Path(sys.argv[1]).resolve())

def save(path, data):
    path.write_text(json.dumps(data))
    return str(path)

def digest(data):
    return hashlib.sha256(json.dumps(data, sort_keys=True, separators=(',', ':')).encode()).hexdigest()

def git(repo, *args):
    return subprocess.check_output(['git', *args], cwd=repo, text=True).strip()

def checkout(name):
    work = root/name
    work.mkdir()
    git(work,'init','-q')
    (work/'data').write_text(name)
    git(work,'add','.')
    git(work,'-c','user.name=Fixture','-c','user.email=fixture@example.invalid','commit','-qm','test')
    return work

def node(i, delay=.01, *, deps=(), fail=False, lease=None, role='test', timeout=4000):
    return dict(nodeId=f'n-{i:012x}', order=i, role=role, testIds=[f't-{i}'], runner='command',
                bus='local', requires=[f'n-{d:012x}' for d in deps],
                resources=[] if not lease else [{'id':lease,'mode':'exclusive','scope':'host'}],
                isolation='declared', declarationChanged=False, predictability='stable',
                environment={'cloud':False},cost=dict(cpu=1,ramMb=64,gpu=0),
                launch=dict(argv=[sys.executable,'-c',f'import time,sys;time.sleep({delay});sys.exit({int(fail)})'],
                            cwd='.',envAllow=['PATH'],timeoutMs=timeout,stop={'mode':'kill-tree'}))

def job(name, work, gen, nodes, *, review='one', parents=(), timeout=10000, retry=None):
    subject=dict(prHeadSha=git(work,'rev-parse','HEAD'),baseSha=git(work,'rev-parse','HEAD'),
                 treeHash=git(work,'rev-parse','HEAD^{tree}'))
    labels={t:['domain:a','domain:b'] for n in nodes for t in n['testIds']}
    mandatory=[n['testIds'][0] for n in nodes if n['role']=='test']
    plan=dict(schema='augur.execution-plan/1',repository='Example/Repo', subject=subject,
              definitionDigest=digest(nodes),bundles=['domain:a','domain:b'],selectedBy=labels,
              requiredTestIds=mandatory,nodes=nodes)
    plan.update(planDigest=digest(plan),executionPlanId='xp_'+name)
    ticket=dict(schema='revisor.plan-ticket/1', poolDigest=digest(limits),repository=plan['repository'],
                planDigest=plan['planDigest'],requiredTestIds=mandatory,subject=subject,reviewId=review,
                series='fixture',generation=gen,timeoutMs=timeout,dependsOn=list(parents))
    if retry:
        ticket['retryOf']=retry
    cmd=[binary,'plan-run','--worktree',str(work),'--outcomes',str(root/name),
         '--plan',save(root/(name+'.plan'),plan),'--speculate',str(root),
         '--ticket',save(root/(name+'.ticket'),ticket)]
    return cmd,digest(ticket)

def launch(job):
    start=time.monotonic()
    p=subprocess.Popen(job[0],text=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    line=p.stdout.readline()
    if not line:
        raise AssertionError(p.stderr.read())
    decision=json.loads(line)
    assert time.monotonic()-start < 1 and decision['state']=='pending' and not decision['publishable']
    print('decision',json.dumps(decision),flush=True)
    return p

def end(p, code=3):
    out=p.stdout.read()
    err=p.stderr.read()
    p.wait(timeout=15)
    print('exit',p.returncode,err.strip(),out.strip(),flush=True)
    assert p.returncode==code,(p.returncode,code,err,out)
    if code==1:
        return None
    result=json.loads(out)
    assert not result['publishable']
    return result

def state(key):
    return json.loads((root/'queue.json').read_text())[key]

def until(key, field, value):
    for _ in range(200):
        if state(key)[field]==value:
            return
        time.sleep(.01)
    raise AssertionError(state(key))

def exercise():
    a,b=checkout('a'),checkout('b')
    ordinary=job('success',a,1,[node(1,.25),node(2,.04),node(3,deps=[1,2])])
    proc=launch(ordinary)
    duplicate=end(launch(ordinary))
    assert duplicate['duplicate'] and duplicate['verification'] in ('queued','running','awaiting_seal')
    result=end(proc)
    assert result['verification']=='awaiting_seal' and result['summary']['peakParallel']==2
    rows=result['summary']['nodes']
    assert rows[1]['finishedAtMs'] < rows[0]['finishedAtMs'] <= rows[2]['startedAtMs']
    assert len(result['selectedBy']['t-1'])==2
    assert end(launch(ordinary))['duplicate']
    # Only the matching Augur seal, including all results and node runs, completes a plan.
    plan=json.loads((root/'success.plan').read_text())
    binding={k:plan[k] for k in ('executionPlanId','planDigest','definitionDigest','subject','requiredTestIds','bundles')}
    runs=state(ordinary[1])['nodeRuns']
    evidence=dict(repository=plan['repository'],bus='execution-plan',headSha=plan['subject']['prHeadSha'],
                  status='passed',plan=dict(binding,generation=1),nodes=[
                      dict(nodeId=i,nodeRunId=r,termination='exited') for i,r in runs.items()],
                  results=[dict(nodeId=n['nodeId'],testId=n['testIds'][0],status='passed') for n in plan['nodes']])
    def seal(record):
        return (ordinary[0]+['--seal',save(root/'seal.json',record)],ordinary[1])
    end(launch(seal(dict(evidence,results=evidence['results'][1:]))),1)
    end(launch(seal(dict(evidence,plan=dict(binding,generation=2)))),1)
    end(launch(seal(dict(evidence,nodes=evidence['nodes']+[evidence['nodes'][0]]))),1)
    assert end(launch(seal(evidence)),0)['verification']=='passed'
    end(launch(seal(evidence)),0)
    end(launch(seal(dict(evidence,status='error'))),1)
    bad=job('collision',a,1,[node(1)])
    end(launch(bad),1)
    timeout=job('deadline',a,2,[node(1,.6,timeout=50),node(2,deps=[1])])
    assert [n['termination'] for n in end(launch(timeout),2)['summary']['nodes']]==['timed_out','not_started']
    retried=job('retry',a,3,[node(1,.6,timeout=50),node(2,deps=[1])],retry=timeout[1])
    end(launch(retried),2)
    assert state(retried[1])['attempt']==2
    end(launch(ordinary),1)
    end(launch(seal(evidence)),1)
    for gen in range(4,7):
        fail=job('fail'+str(gen),a,gen,[node(1,.45,fail=True),node(2,deps=[1])])
        dependent=job('dependent'+str(gen),b,gen,[node(1,1.6)],review='two',parents=[fail[1]])
        first=launch(fail)
        second=launch(dependent)
        assert end(first,2)['failedTestIds']==['t-1']
        cancelled=end(second,2)
        assert cancelled['verification']=='cancelled' and cancelled['replan']
        assert cancelled['cause']==fail[1]
        # Recompute the failed generation with a corrected plan and rerun its follower.
        if gen==6:
            recovery=job('corrected',a,7,[node(1)])
            end(launch(recovery))
            end(launch(job('recomputed',b,7,[node(1)],review='two',parents=[recovery[1]])))
        else:
            # A new definition is a separate test, not a retry of the same plan.
            (a/'data').write_text(str(gen))
            git(a,'-c','user.name=Fixture','-c','user.email=fixture@example.invalid','commit','-qam','next')
    cleanup=node(3,role='cleanup')
    cleanup['cleanupOf']='n-000000000001'
    old=job('old',a,8,[node(1,role='setup'),node(2,3,deps=[1]),cleanup])
    first=launch(old)
    until(old[1],'held',True)
    for _ in range(120):
        if (root/'old'/'n-000000000001.json').exists():
            break
        time.sleep(.02)
    new=job('new',b,9,[node(1,.08)])
    second=launch(new)
    superseded=end(first,2)
    assert superseded['verification']=='superseded'
    assert superseded['summary']['nodes'][-1]['exitCode']==0
    end(second)
    end(launch(old),1)
    # Cross-PR exclusion and aggregate slot/CPU/RAM reservation.
    first_job=job('db1',a,10,[node(1,.5,lease='db')])
    other=job('db2',b,10,[node(1,.1,lease='db')],review='two')
    one=launch(first_job)
    until(first_job[1],'held',True)
    two=launch(other)
    assert not state(other[1])['held']
    end(one)
    end(two)
    end(launch(job('cycle',a,11,[node(1,deps=[2]),node(2,deps=[1])])),1)
    end(launch(job('unknown',a,11,[node(1,deps=[2])])),1)
    too_big=node(1)
    too_big['cost']['ramMb']=1024
    end(launch(job('oversize',a,11,[too_big])),1)
    foreign=node(1)
    foreign['environment']['cloud']=True
    end(launch(job('external',a,11,[foreign])),1)
    wrong=job('changed',a,11,[node(1)])
    (a/'data').write_text('changed')
    end(launch(wrong),1)
    git(a,'restore','data')
    stop=job('stop',a,11,[node(1,3)],review='stop')
    stopping=launch(stop)
    until(stop[1],'held',True)
    time.sleep(.15)
    stopping.terminate()
    cancelled=end(stopping,2)
    assert cancelled['verification']=='cancelled' and not state(stop[1])['held']
    # A dead controller cannot grant its resources to a restart.
    crash=job('crash',a,11,[node(1,.55,lease='disk')])
    dead=launch(crash)
    until(crash[1],'held',True)
    dead.kill()
    dead.wait(timeout=5)
    retry=end(launch(crash),2)
    assert retry['verification']=='quarantined' and state(crash[1])['held']
    blocked=end(launch(job('blocked',b,12,[node(1,lease='disk')],timeout=250)),2)
    assert blocked['verification']=='timed_out' and not (root/'blocked').exists()
    time.sleep(.6) # isolated fixture's bounded child may have survived the hard kill

if __name__=='__main__':
    with tempfile.TemporaryDirectory() as folder:
        root=Path(folder)
        limits=dict(schema='revisor.plan-pool/1',repository='Example/Repo',maxParallel=3,
                    cpu=3,ramMb=192,os='linux',arch='x64',environmentDigest=digest('ci'),policyDigest=digest('rules'))
        save(root/'limits.json',limits)
        exercise()
