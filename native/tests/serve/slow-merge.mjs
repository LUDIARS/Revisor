#!/usr/bin/env node
// What `revisor-native serve` answers while a merge is stuck in git (a `git` on PATH that hangs):
// health, the list, the release state and a submission within a second, although the submitted
// repository has no merge clone yet; and a head that conflicts with its base comes back from the review
// worker as action_required. The Node modules only seed the state DB.
//
//   node native/tests/serve/slow-merge.mjs --bin <build>/revisor-native
import { execFileSync, spawn } from "node:child_process";
import { chmodSync, existsSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { createServer } from "node:net";
import { tmpdir } from "node:os";
import { delimiter, dirname, join, resolve } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import { randomBytes } from "node:crypto";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) if (name.startsWith("REVISOR_")) delete process.env[name];
const { LocalPrStore } = await load("src/state-store.mjs");
const { resolveDbTarget } = await load("src/db-target.mjs");
const { writeWorkflowToken } = await load("src/config.mjs");
const { tryAcquireLock } = await load("src/file-lock.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
const LIMIT_MS = 1000;
// A made-up token for the temporary config only.
const WORKFLOW_TOKEN = `slow-${randomBytes(9).toString("base64url")}`;

const root = mkdtempSync(join(tmpdir(), "revisor-slow-merge-"));
const tools = join(root, "tools");
const marker = join(root, "merge-is-in-git");
const release = join(root, "let-git-go");
mkdirSync(tools);

// Every clone and fetch hangs until the test lets it go, as over a large repository.
const realGit = execFileSync("sh", ["-c", "command -v git"], { encoding: "utf8" }).trim();
writeFileSync(join(tools, "git"), `#!/bin/sh
for argument in "$@"; do
  case "$argument" in
    clone|fetch)
      : > "${marker}"
      waited=0
      while [ ! -e "${release}" ] && [ $waited -lt 300 ]; do sleep 0.1; waited=$((waited + 1)); done ;;
  esac
done
exec "${realGit}" "$@"
`);
chmodSync(join(tools, "git"), 0o755);

function checkout(name) {
  const path = join(root, name);
  mkdirSync(path);
  const git = (...gitArgs) => execFileSync("git", ["-c", "user.name=test", "-c", "user.email=test@localhost", ...gitArgs],
    { cwd: path, encoding: "utf8" }).trim();
  const commit = (branch, text) => {
    git("switch", "-q", "-C", branch, "main");
    writeFileSync(join(path, "file.txt"), text);
    git("commit", "-q", "-am", `${branch} の変更`);
    return git("rev-parse", "HEAD");
  };
  git("init", "-q", "-b", "main");
  writeFileSync(join(path, "file.txt"), "first\n");
  git("add", "-A");
  git("commit", "-q", "-m", "first");
  const base = git("rev-parse", "HEAD");
  const ready = commit("feat/ready", "ready\n");
  commit("feat/clash", "clash\n");
  git("switch", "-q", "main");
  return { path, base, ready, git };
}

const held = checkout("Held");
const free = checkout("Free");

/** A server on a state DB of its own with `sources` registered. */
async function serve(name, sources, seed) {
  const directory = join(root, name);
  mkdirSync(directory);
  const environment = { REVISOR_CONFIG_PATH: join(directory, "config.json"), REVISOR_KEY_PATH: join(directory, "config.key") };
  writeWorkflowToken(WORKFLOW_TOKEN, environment);
  const store = new LocalPrStore({ path: join(directory, "revisor.db"), database: resolveDbTarget({}), legacyPath: join(directory, "revisor.state.json") });
  for (const [repository, source] of Object.entries(sources)) {
    await store.registerRepository({ repository, rootPath: source.path, baseRef: "main", testCases: [{ name: "unit", command: "true" }] });
  }
  const seeded = seed ? await seed(store) : null;
  await store.close();
  const port = await new Promise((ready, reject) => {
    const server = createServer();
    server.once("error", reject);
    server.listen(0, "127.0.0.1", () => { const { port: unused } = server.address(); server.close(() => ready(unused)); });
  });
  const child = spawn(bin, ["serve", "--port", String(port)], {
    cwd: directory,
    env: { PATH: `${tools}${delimiter}${process.env.PATH}`, HOME: directory, ...environment },
    stdio: ["ignore", "pipe", "inherit"],
  });
  await new Promise((ready, reject) => {
    child.once("exit", (code) => reject(new Error(`revisor-native serve exited with ${code}`)));
    child.stdout.on("data", (chunk) => { if (String(chunk).includes(`http://127.0.0.1:${port}`)) ready(); });
  });
  const send = async (method, path, body) => {
    const started = performance.now();
    const response = await fetch(`http://127.0.0.1:${port}${path}`, {
      method,
      headers: { authorization: `Bearer ${WORKFLOW_TOKEN}`, ...(body ? { "content-type": "application/json" } : {}) },
      body: body ? JSON.stringify(body) : undefined,
    });
    const value = await response.json();
    return { status: response.status, value, ms: performance.now() - started };
  };
  const stop = async () => {
    child.removeAllListeners("exit");
    await new Promise((done) => { child.once("exit", done); child.kill("SIGTERM"); });
  };
  const submit = (head_ref) => send("POST", "/v1/local-prs", { repository: "Example/Free", title: `${head_ref} の提出`,
    body: "## 実装内容\n- 変更\n\n## 受け入れ条件\n- 動く", head_ref, author: "author" });
  return { directory, seeded, send, submit, stop };
}

const waitFor = async (check, ms) => {
  const until = Date.now() + ms;
  for (;;) {
    const found = await check();
    if (found || Date.now() > until) return found;
    await new Promise((next) => setTimeout(next, 100));
  }
};

let failures = 0;
const expect = (label, ok, detail) => {
  if (!ok) failures += 1;
  console.log(`${ok ? "ok" : "FAIL"} ${label}${ok ? "" : `: ${JSON.stringify(detail).slice(0, 800)}`}`);
};
async function duringMerge() {
  const { send, submit, stop, seeded: merging } = await serve("merging", { "Example/Held": held, "Example/Free": free }, async (store) => {
    // A held presence lock stands in for a running worker, so no review starts.
    tryAcquireLock(join(root, "merging", "revisor.db.worker"), { label: "worker" });
    const created = await store.createPullRequest({ repository: "Example/Held", title: "審査済み", body: "本文", author: "author",
      headRef: "feat/ready", baseRef: "main", baseSha: held.base, headSha: held.ready });
    return store.updatePullRequest(created.id, { checkStatus: "test_ok", reviewedHeadSha: held.ready });
  });
  try {
    let merged = null;
    const merge = send("POST", `/v1/local-prs/${merging.id}/merge`, {}).then((answer) => { merged = answer; });
    expect("the merge reached git", await waitFor(() => existsSync(marker), 10_000), "no clone or fetch started");
    const answers = {
      health: await send("GET", "/api/health"),
      list: await send("GET", "/v1/local-prs"),
      "release state": await send("GET", "/v1/repositories/Example%2FFree/release-state"),
      submission: await submit("feat/ready"),
    };
    expect("the merge is still running", merged === null, merged);
    for (const [label, answer] of Object.entries(answers)) {
      expect(`${label} within ${LIMIT_MS} ms`, answer.status < 300 && answer.ms < LIMIT_MS, answer);
    }
    const queued = answers.submission.value.pullRequest;
    expect("the submission is queued", queued?.checkStatus === "queued" && Boolean(queued.jobId), answers.submission);
    const closing = await send("POST", `/v1/local-prs/${merging.id}/close`, { reason: "取り下げ" });
    expect("a PR being merged cannot be closed", closing.status === 400 && /being merged/.test(closing.value.error)
      && closing.value.code === "REVISOR_MERGE_IN_PROGRESS", closing);
    const early = await send("POST", `/v1/local-prs/${queued.id}/close`, { reason: "取り下げ" });
    expect("closing a queued PR names the review", early.status === 400 && early.value.code === "REVISOR_REVIEW_IN_PROGRESS", early);
    const bare = await send("POST", `/v1/local-prs/${queued.id}/close`, {});
    expect("closing needs a reason", bare.status === 400 && bare.value.code === "REVISOR_INVALID_ARGUMENT", bare);
    const unknown = await send("POST", "/v1/local-prs/none/close", { reason: "取り下げ" });
    expect("an unknown PR is named", unknown.status === 400 && unknown.value.code === "REVISOR_LOCAL_PR_NOT_FOUND", unknown);
    writeFileSync(release, "");
    await merge;
    expect("the merge ended once git went on", merged !== null, merged);
  } finally {
    writeFileSync(release, "");
    await stop();
  }
}

async function conflictingSubmission() {
  // The base moves under feat/clash and feat/ready.
  writeFileSync(join(free.path, "file.txt"), "moved\n");
  free.git("commit", "-q", "-am", "base が進む");
  const { send, submit, stop, seeded } = await serve("clashing", { "Example/Free": free }, async (store) => {
    const pull = async (title, checkStatus) => {
      const created = await store.createPullRequest({ repository: "Example/Free", title, body: "本文", author: "author",
        headRef: "feat/ready", baseRef: "main", baseSha: free.base, headSha: free.ready });
      return (await store.updatePullRequest(created.id, { checkStatus, reviewedHeadSha: free.ready })).id;
    };
    return { ready: await pull("審査済み", "test_ok"), failed: await pull("審査で差し戻し", "action_required") };
  });
  try {
    const conflict = await send("POST", `/v1/local-prs/${seeded.ready}/merge`, {});
    expect("a conflicting merge is named", conflict.status === 400 && conflict.value.code === "REVISOR_MERGE_CONFLICT", conflict);
    const gate = await send("POST", `/v1/local-prs/${seeded.failed}/merge`, {});
    expect("a merge before the gate is named", gate.status === 400 && gate.value.code === "REVISOR_GATE_NOT_PASSED", gate);
    const clash = await submit("feat/clash");
    const id = clash.value.pullRequest?.id;
    expect("a conflicting submission is accepted", clash.status < 300 && Boolean(id), clash);
    const settled = await waitFor(async () => {
      const { value } = await send("GET", `/v1/local-prs/${id}`);
      return ["queued", "running"].includes(value.pullRequest?.checkStatus) ? null : value.pullRequest;
    }, 30_000);
    expect("the worker gives it back with the conflict", settled?.checkStatus === "action_required"
      && /conflicts with the current 'main' in 1 file\(s\): "file\.txt"/.test(settled.reasons?.[0] ?? "") && !settled.reviewedHeadSha, { reasons: settled?.reasons, checkStatus: settled?.checkStatus, reviewedHeadSha: settled?.reviewedHeadSha });
  } finally {
    await stop();
  }
}

try {
  await duringMerge();
  await conflictingSubmission();
} finally {
  rmSync(root, { recursive: true, force: true, maxRetries: 20, retryDelay: 200 });
}
console.log(failures ? `slow merge: ${failures} check(s) failed` : "slow merge: every check passed");
process.exit(failures ? 1 : 0);
