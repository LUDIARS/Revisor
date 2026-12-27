# Domain: review-queue-scheduling
"""Isolated POSIX fixture. No Cc, GitHub or cloud service. Only fixed local workloads."""
import concurrent.futures
import hashlib
import json
import math
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time

if not __debug__:
    raise RuntimeError("assertions required")
Path = pathlib.Path
if len(sys.argv) != 3 or sys.argv[2] != "--start-synthetic":
    raise SystemExit("usage: smoke.py revisor-native --start-synthetic")
binary = Path(sys.argv[1]).resolve()
folder = Path(__file__).parent
example = json.loads((folder / "input.json").read_text())
flow = json.loads((folder / "flow.json").read_text())
queue, verify = flow["states"][:2]
assert flow["start"] == {"by": ["person"], "once": "entity"}
assert queue["decision"]["role"] == "reviewer" and queue["result"]["recorded"] == verify["id"]
assert queue["ask"] == "synthetic.review.run" and verify["ask"] == "synthetic.review.verify"
assert example["pr"] == "synthetic-17" and example["suite"] == "full"
sleeps = {"lint": "0.18", "build": "0.26", "unit": "0.22", "soak": "0.42", "integration": "0.10"}


def digest(data):
    return hashlib.sha256(json.dumps(data, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


def log(**data):
    print(json.dumps(data, separators=(",", ":")), flush=True)


def git(*args):
    return subprocess.check_output(["git", *args], cwd=repo).decode().strip()


def request(op, reject=False, **fields):
    event = dict(op=op, **fields)
    result = subprocess.run([binary, "review-queue", db], text=True, input=json.dumps(event),
                            capture_output=True, timeout=15)
    if reject:
        assert result.returncode == 2
        return
    assert result.returncode == 0 and not result.stderr, (op, result.stderr)
    response = json.loads(result.stdout)
    assert response["formalPass"] is False
    return response["result"]


def make_plan(generation):
    checks = []
    for name, seconds in sleeps.items():
        checks.append(dict(id=name, version="v1", inputs=digest([tree, name, seconds]),
                           environment=digest("local-posix-sleep-v1"), cpu=1, ramMiB=64, exclusive=[],
                           isolation="declared", lane="long" if name == "soak" else "short",
                           needs=["build", "unit"] if name == "integration" else [], timeoutMs=10000))
    return dict(repository="fixture/sample", pr=int(example["pr"].split("-")[1]), head=head, base=base,
                policy=example["policy"], generation=generation, ttlMs=example["ttl-ms"], checks=checks)


def identity(offer):
    return dict(run=offer["run"], id=offer["id"], ticket=offer["job"]["ticket"])


def execute(offer):
    key = identity(offer)
    name = key["id"]
    assert offer["plan"] == plan and key["run"] == digest(plan)
    request("ack", **key)
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        path = Path(tmp)
        work = path / "work"
        shutil.copytree(repo, work)
        out = path / "out"
        launch = dict(argv=["sleep", sleeps[name]], cwd=".", envAllow=["PATH"], timeoutMs=5000,
                      stop={"mode": "kill-tree"})
        node = dict(nodeId=name, order=1, role="test", testIds=[name], requires=[], isolation="declared",
                    resources=[], environment={"profile": "fixture"}, launch=launch)
        xp = dict(schema="augur.execution-plan/1", executionPlanId=key["run"], planDigest=digest(node), nodes=[node])
        (path / "plan.json").write_text(json.dumps(xp))
        start = time.monotonic_ns()
        with subprocess.Popen([binary, "plan-run", "--plan", path / "plan.json", "--worktree", work,
                               "--outcomes", out, "--max-parallel", "1", "--generation", str(plan["generation"])],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as child:
            if name == "soak":
                time.sleep(0.10)
                request("beat", **key, seq=1, checkpoint=digest([name, "running"]))
                job = request("status")["runs"][key["run"]]["jobs"][name]
                assert job["seq"] == 1 and child.poll() is None
            stdout, stderr = child.communicate(timeout=12)
        end = time.monotonic_ns()
        assert child.returncode == 0 and not stderr, (stdout, stderr)
        outcome = json.loads((out / (name + ".json")).read_text())
        assert outcome["treeHashAtStart"] == outcome["treeHashAtEnd"] == tree
        assert outcome["nodeId"] == name and outcome["executionPlanId"] == key["run"]
        assert outcome["generation"] == plan["generation"] and outcome["planDigest"] == xp["planDigest"]
        assert outcome["termination"] == "exited" and outcome["exitCode"] == 0
        assert not (out / (name + ".stderr")).read_bytes()
        request("finish", **key, evidence=digest(outcome), head=head, base=base, exit=outcome["exitCode"])
        return dict(id=name, start=outcome["startedAt"], end=outcome["finishedAt"],
                    ms=round((end-start)/1e6, 2), stderr=stderr, exit=outcome["exitCode"],
                    interval=(start, end))


def init(slots):
    global db
    db = root / str(slots)
    db.mkdir()
    request("init", capacity=dict(slots=slots, cpu=slots, ramMiB=64*slots, cpuMs=10000000))


def verify_fixture(expected, actual, notifications):
    # Synthetic provider only. Bind all declared fields and require receipt of the exact output.
    return (set(expected) == set(verify["expect"]) and actual == expected
            and (actual["run"], actual["receipt"]) in notifications)


def batch(slots, generation, parallel):
    global plan
    plan = make_plan(generation)
    start = time.monotonic()
    run = request("submit", plan=plan)
    assert run == digest(plan)
    pending = request("status")["runs"][run]
    assert all(j["state"] == "queued" for j in pending["jobs"].values())
    completed = []
    futures = set()
    while len(completed) < len(sleeps):
        while len(futures) < slots:
            offer = request("claim")
            if offer is None:
                break
            futures.add(parallel.submit(execute, offer))
        assert futures
        done, futures = concurrent.futures.wait(futures, return_when=concurrent.futures.FIRST_COMPLETED)
        completed.extend(f.result() for f in done)
    saved = request("status")["runs"][run]
    assert saved["state"] == "reported"
    assert {k: j["state"] for k, j in saved["jobs"].items()} == {k: "exited-zero" for k in sleeps}
    assert saved["jobs"]["soak"]["seq"] == 1
    # In-memory mock receipt only. The real notification outbox is not opened.
    receipt = digest(saved)
    notices = {(run, receipt)}
    notices.add((run, digest(request("status")["runs"][run])))
    expected = dict(pr=example["pr"], head=head, base=base, generation=generation,
                    policy=example["policy"], run=run, receipt=receipt)
    assert len(notices) == 1 and verify_fixture(expected, expected.copy(), notices)
    assert not verify_fixture(expected, dict(expected, head=base), notices)
    assert not verify_fixture(expected, expected, set())
    times = {job["id"]: job.pop("interval") for job in completed}
    assert times["integration"][0] > max(times[k][1] for k in ("build", "unit"))
    peak = max(sum(c <= a < d for c, d in times.values()) for a, _ in times.values())
    assert 1 <= peak <= slots and (slots == 1 or peak >= 2)
    wall = round(1000*(time.monotonic()-start), 2)
    log(slots=slots, generation=generation, run=run, jobs=completed, peak=peak, wallMs=wall,
        pending=True, mockNoticeCount=len(notices), formalPass=False)
    return wall


def recovery():
    init(2)
    p = make_plan(1)
    p["checks"] = [p["checks"][3]]
    with concurrent.futures.ThreadPoolExecutor(4) as threads:
        ids = list(threads.map(lambda _: request("submit", plan=p), range(4)))
        assert len(set(ids)) == 1
        offers = list(filter(None, threads.map(lambda _: request("claim"), range(4))))
        assert len(offers) == 1
    first = identity(offers[0])
    # Drop the ACK response and terminate the client. A new CLI process reconciles the commit.
    lost = subprocess.run([binary, "review-queue", db], input=json.dumps(dict(op="ack", **first)),
                          stdout=subprocess.DEVNULL, text=True, timeout=10)
    assert lost.returncode == 0
    assert request("status")["runs"][ids[0]]["jobs"]["soak"]["state"] == "running"
    request("ack", True, **first)
    mark = digest("fixture-progress")
    request("beat", **first, seq=1, checkpoint=mark)
    request("transient", **first, head=head, base=base, evidence=digest("temporary"))
    resumed = request("claim")
    key = identity(resumed)
    assert resumed["job"]["checkpoint"] == mark and key["ticket"] != first["ticket"]
    request("ack", **key)
    request("finish", True, **first, head=head, base=base, exit=0, evidence=mark)
    p.update(generation=2, head=base)
    request("submit", plan=p)
    request("finish", True, **key, head=head, base=base, exit=0, evidence=mark)
    request("stopped", **key)
    next_key = identity(request("claim"))
    request("ack", **next_key)
    assert request("finish", **next_key, head=base, base=base, exit=7, evidence=mark) == "failed"
    history = request("status")["journal"]
    assert [j["op"] for j in history].count("transient") == 1
    assert history[-1]["exit"] == 7 and history[-1]["state"] == "failed"
    log(recovery="ok", lostAckRecovered=True, history=history, concurrentSubmissions=4, offers=1, transient=1, staleRejected=2, injectedExit=7)


def summary(samples):
    return {str(p): sorted(samples)[math.ceil(len(samples)*p/100)-1] for p in (50, 95)}


with tempfile.TemporaryDirectory() as name:
    root = Path(name)
    repo = root / "repo"
    repo.mkdir()
    git("init", "-q")
    revisions = []
    for text in ("before", "after"):
        (repo / "fixture").write_text(text)
        git("add", "fixture")
        git("-c", "user.name=Fixture", "-c", "user.email=test@example.invalid", "commit", "-qm", text)
        revisions.append(git("rev-parse", "HEAD"))
    base, head = revisions
    tree = git("rev-parse", "HEAD^{tree}")
    log(base=base, head=head, tree=tree)
    recovery()
    for slots in (1, 4):
        init(slots)
        with concurrent.futures.ThreadPoolExecutor(slots) as threads:
            started = time.monotonic()
            measurements = [batch(slots, n, threads) for n in range(1, 11)]
            log(slots=slots, wallMs=summary(measurements), totalSeconds=round(time.monotonic()-started, 2))
            if slots == 4:
                started = time.monotonic()
                soak = []
                while time.monotonic()-started < 15 and len(soak) < 22:
                    soak.append(batch(slots, 11+len(soak), threads))
                log(soakRounds=len(soak), wallMs=summary(soak), totalSeconds=round(time.monotonic()-started, 2))
