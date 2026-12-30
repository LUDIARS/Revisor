"""Linux IPC, actual serve and link_peer, throwaway Cernere, DB and conflicting git branches."""
import contextlib
import hashlib
import json
import os
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile

WORKER = "concordia_worker_test"
BIN = Path(sys.argv[1]).resolve()


def require(ok, name, actual):
    print(("PASS" if ok else "FAIL"), name, json.dumps(actual, ensure_ascii=False), flush=True)
    if not ok:
        raise RuntimeError(name)


def prepare(run, root):
    (root / "Excubitor" / "catalog").mkdir(parents=True)
    repo = root / "Free"
    repo.mkdir()

    def git(*args):
        run("git", "-C", repo, "-c", "user.name=test", "-c", "user.email=test@localhost", *args)

    git("init", "-q", "-b", "main")
    for branch in ("base", "feat/clash", "main"):
        if branch == "feat/clash":
            git("switch", "-q", "-c", branch)
        elif branch == "main":
            git("switch", "-q", branch)
        (repo / "file.txt").write_text(branch + "\n")
        git("add", "file.txt")
        git("commit", "-q", "-m", branch)
    registration = dict(repository="Example/Free", rootPath=str(repo), baseRef="main",
                        testCases=[dict(name="unit", command="false")])
    messages = [dict(op="open", handle="db", path=str(root / "revisor.db"), kind="pr"),
                dict(op="call", handle="db", method="registerRepository", args=[registration])]
    replies = run(BIN / "revisor-native", "store", input="".join(json.dumps(m) + "\n" for m in messages))
    if len(replies.splitlines()) != 2 or any("result" not in json.loads(line) for line in replies.splitlines()):
        raise RuntimeError("failed to seed isolated repository")


def hello(path, version):
    # Stop at the first TLS record, before certificate verification. An unavailable socket fails the test.
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    ctx.set_alpn_protocols([f"ludiars-service/{version}"])
    out = ssl.MemoryBIO()
    tls = ctx.wrap_bio(ssl.MemoryBIO(), out, server_hostname="localhost")
    with contextlib.suppress(ssl.SSLWantReadError):
        tls.do_handshake()
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(5)
        sock.connect(str(path))
        sock.sendall(out.read())
        return sock.recv(7, socket.MSG_WAITALL)


@contextlib.contextmanager
def child(env, root, *args):
    with subprocess.Popen(args, cwd=root, env=env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
        try:
            yield proc
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                raise


def exercise(peer, path):
    def call(op, params, chain=None, service="concordia"):
        request = dict(operation=op, params=params, service=service)
        if chain:
            request["chain"] = chain
        peer.stdin.write(json.dumps(request) + "\n")
        peer.stdin.flush()
        return json.loads(peer.stdout.readline())

    v4 = hello(path, 4)
    require(len(v4) == 7 and v4[0] == 22 and v4[5] == 2, "request ALPN v4 ServerHello", v4.hex())
    v3 = hello(path, 3)
    require(v3 == b"" or (v3[:1] == b"\x15" and v3[5:] == bytes([2, 120])),
            "request ALPN v3 refused", v3.hex() or "closed before ServerHello")
    first = call(0x080D, {}, service=WORKER)["body"]
    require(first["resync"] is True and first["position"] >= 1, "request worker wait", first)
    for name, service, op, params, chain, expected in [
        ("worker review", WORKER, 0x0804, {"localPrId": "none"}, "denied", 0x0803),
        ("unauthorized wait", "memoria", 0x080D, {}, None, 0x0803),
        ("invalid read", "concordia", 0x0802, {}, None, 0x0804),
        ("missing review", "concordia", 0x0804, {"localPrId": "none"}, "missing", 0x0807),
        ("invalid submit", "concordia", 0x0803, {}, "invalid", 0x0804),
    ]:
        refusal = call(op, params, chain, service)
        require(refusal == {"code": expected}, "request rejected " + name, refusal)

    submission = dict(repository="Example/Free", headRef="feat/clash", title="ぶつかる変更",
                      body="## 実装内容\n- 変更\n\n## 受け入れ条件\n- 動く")
    end = call(0x0803, submission, "submit")
    require(end.get("state") == "succeeded" and end["data"]["checkStatus"] == "action_required"
            and end["units"]["accept"] == "succeeded committed", "response submit conflict", end)
    replay = call(0x0803, submission, "submit")
    require(replay == end, "response replay same submission", replay)
    pr = {"localPrId": end["data"]["localPrId"]}
    reviewed = call(0x0804, pr, "review")
    require(reviewed.get("state") == "succeeded" and reviewed["data"]["checkStatus"] == "action_required"
            and reviewed["data"]["localPrId"] == pr["localPrId"], "response review blocked", reviewed)
    read = call(0x0802, pr)["body"]
    require(read["id"] == pr["localPrId"] and read["checkStatus"] == reviewed["data"]["checkStatus"]
            and read["decision"]["mergeable"] is False and "reviewReport" not in read and "reviewerOutput" not in read,
            "response status without report body", [read["id"], read["checkStatus"], read.get("decision")])
    denied = call(0x0809, dict(pr, part="review"), service=WORKER)
    require(denied == {"code": 0x0803}, "request rejected worker evidence", denied)
    report = call(0x0809, dict(pr, part="review"))["body"]
    require(report["headSha"] == read["headSha"] and report["digest"] == hashlib.sha256(report["text"].encode()).hexdigest()
            and bool(json.loads(report["text"])["entries"]), "response evidence", [report["headSha"], report["digest"]])
    position = {key: first[key] for key in ("epoch", "position")}
    change = call(0x080D, position, service=WORKER)["body"]
    require(change["epoch"] == first["epoch"] and change["position"] > first["position"], "response state change", change)


def main(root):
    env = dict(PATH=os.environ["PATH"], HOME=str(root), XDG_RUNTIME_DIR=str(root), LANG="C.UTF-8",
               REVISOR_CONFIG_PATH=str(root / "config.json"), REVISOR_KEY_PATH=str(root / "config.key"))

    def run(*args, input=None):
        return subprocess.run(args, cwd=root, env=env, text=True, input=input, check=True, stdout=subprocess.PIPE).stdout

    prepare(run, root)
    with child(env, root, BIN / "revisor_native_link_peer", "concordia", "memoria", WORKER) as peer:
        setup = json.loads(peer.stdout.readline())
        env.update(REVISOR_SERVICE_LINK_NAME=setup["name"], REVISOR_SERVICE_LINK_CERNERE_NAME=setup["cernereName"])
        run(BIN / "revisor", "config", "service-link", "set", "--stdin", input=json.dumps(setup["config"]))
        status = run(BIN / "revisor", "config", "service-link", "status")
        require(status == "configured\n", "service-link config", status == "configured\n")
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = str(probe.getsockname()[1])
        with child(env, root, BIN / "revisor-native", "serve", "--port", port) as server:
            for line in server.stdout:
                if f"http://127.0.0.1:{port}/" in line:
                    break
            else:
                raise RuntimeError("serve did not start")
            exercise(peer, root / "celeritas" / (setup["name"] + ".sock"))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="sfpc-", dir="/tmp") as directory:
        main(Path(directory))
