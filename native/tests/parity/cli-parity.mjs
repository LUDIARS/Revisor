#!/usr/bin/env node
// Stage 2 parity for the CLI: runs the same commands through `node src/cli.mjs` and the native
// `revisor`, both pointed at one fake Revisor API (a local HTTP server that answers from a table),
// and fails on any difference in stdout, stderr, exit code, or the requests each one sent
// (method, path and query, accept / content-type / authorization, body).
//
//   node native/tests/parity/cli-parity.mjs --bin <build>/revisor
//
// Config commands run in two fresh config directories and are checked across: what one side wrote
// is read back by the other (status) and decrypted by src/config.mjs.
// Everything lives in a temporary directory that is removed afterwards.
import { spawn, execFileSync } from "node:child_process";
import { createServer } from "node:http";
import { register } from "node:module";
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import { createHash } from "node:crypto";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const cli = join(repoRoot, "src/cli.mjs");
// @ludiars/one-shot is the repository's own package (lib/lapilli/packages/one-shot); map it
// without an install so the parity run needs no node_modules.
const oneShot = pathToFileURL(join(repoRoot, "lib/lapilli/packages/one-shot/src/index.js")).href;
const hookSource = `export async function resolve(specifier, context, next) {
  if (specifier === "@ludiars/one-shot") return { url: ${JSON.stringify(oneShot)}, shortCircuit: true };
  return next(specifier, context);
}`;
const hookUrl = `data:text/javascript,${encodeURIComponent(hookSource)}`;
register(hookUrl);

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const nativeBin = resolve(binIndex === -1 ? "native/build/revisor" : args[binIndex + 1]);

const config = await import(pathToFileURL(join(repoRoot, "src/config.mjs")).href);
const crypto = await import(pathToFileURL(join(repoRoot, "src/crypto.mjs")).href);

const work = mkdtempSync(join(tmpdir(), "revisor-cli-parity-"));
const preload = join(work, "preload.mjs");
writeFileSync(preload, `import { register } from "node:module";\nregister(${JSON.stringify(hookUrl)});\n`);

// ---- fake Revisor API ---------------------------------------------------------------------------
let routes = {};
let requests = [];
const server = createServer((req, res) => {
  const chunks = [];
  req.on("data", (chunk) => chunks.push(chunk));
  req.on("end", () => {
    const body = Buffer.concat(chunks).toString("utf8");
    requests.push({
      method: req.method,
      url: req.url,
      accept: req.headers.accept ?? null,
      contentType: req.headers["content-type"] ?? null,
      authorization: req.headers.authorization ?? null,
      body,
    });
    const key = `${req.method} ${req.url}`;
    const answer = routes[key] ?? routes[`${req.method} ${req.url.split("?")[0]}`] ?? [404, { error: `no route for ${key}` }];
    const [status, payload] = answer;
    const text = typeof payload === "string" ? payload : payload === undefined ? "" : JSON.stringify(payload);
    res.writeHead(status, { "content-type": "application/json" });
    res.end(text);
  });
});
await new Promise((done) => server.listen(0, "127.0.0.1", done));
const port = server.address().port;

function run(command, argv, { env, input }) {
  return new Promise((done) => {
    const child = spawn(command, argv, { env, cwd: work, stdio: ["pipe", "pipe", "pipe"] });
    const out = [];
    const err = [];
    child.stdout.on("data", (chunk) => out.push(chunk));
    child.stderr.on("data", (chunk) => err.push(chunk));
    child.on("close", (code) => done({
      code,
      stdout: Buffer.concat(out).toString("utf8"),
      stderr: Buffer.concat(err).toString("utf8"),
    }));
    // A command that ends without reading its input closes the pipe first; the comparison is about its answer.
    child.stdin.on("error", (error) => { if (error.code !== "EPIPE") throw error; });
    child.stdin.end(input ?? "");
  });
}

function baseEnv(dir, extra = {}) {
  const env = { ...process.env };
  for (const key of Object.keys(env)) {
    if (/^(REVISOR_|GIT_CONFIG|CONCORDIA_)/.test(key)) delete env[key];
  }
  return {
    ...env,
    HOME: dir,
    LANG: "C.UTF-8",
    LC_ALL: "C.UTF-8",
    REVISOR_PORT: String(port),
    REVISOR_CONFIG_PATH: join(dir, "revisor.config.json"),
    REVISOR_KEY_PATH: join(dir, "revisor.config.key"),
    ...extra,
  };
}

async function both(argv, { env, input }) {
  requests = [];
  const node = await run(process.execPath, ["--no-warnings", "--import", preload, cli, ...argv], { env, input });
  const nodeRequests = requests;
  requests = [];
  const native = await run(nativeBin, argv, { env, input });
  return { node: { ...node, requests: nodeRequests }, native: { ...native, requests } };
}

// ---- fixtures -----------------------------------------------------------------------------------
const pr = (number, extra = {}) => ({
  id: `lpr_${number}/a b`,
  number,
  repository: "LUDIARS/Sample",
  title: `サンプルの変更 ${number}`,
  status: "open",
  checkStatus: "passed",
  headRef: `feature/${number}`,
  "10": "index key",
  "2": "another",
  ...extra,
});
const prs = [
  pr(1),
  pr(2, { repository: "LUDIARS/Other", status: "merged", checkoutSync: { state: "behind", detail: "checkout が古い" } }),
  pr(3, { status: "merged", checkoutSync: { state: "in_sync", detail: "ok" } }),
  pr(4, { status: "merged", bypassMerge: { at: "2026-12-01T00:00:00Z", reason: "急ぎ", reviewedAfterRecovery: false } }),
  pr(5, { status: "merged", bypassMerge: { at: "2026-12-02T00:00:00Z", reason: "復旧", reviewedAfterRecovery: true }, title: null }),
  pr(6, { repository: undefined, checkoutSync: { state: "missing", detail: "無い" } }),
];
const repositories = [
  { repository: "LUDIARS/Sample", rootPath: "/srv/repos/sample", baseRef: "main" },
  { repository: "Example/Tool", rootPath: "/srv/repos/tool", workflow: "github" },
  { repository: "Other/Thing", rootPath: "/srv/repos/thing" },
];

// Git checkouts for `repo divergence`.
const gitEnv = {
  ...process.env,
  GIT_AUTHOR_NAME: "Sample Author",
  GIT_AUTHOR_EMAIL: "author@example.invalid",
  GIT_COMMITTER_NAME: "Sample Author",
  GIT_COMMITTER_EMAIL: "author@example.invalid",
  GIT_CONFIG_NOSYSTEM: "1",
  GIT_CONFIG_GLOBAL: "/dev/null",
};
const git = (cwd, ...argv) => execFileSync("git", argv, { cwd, env: gitEnv, encoding: "utf8" }).trim();
function checkout(name, shape) {
  const dir = join(work, "repos", name);
  mkdirSync(dir, { recursive: true });
  git(dir, "init", "-q", "-b", "main");
  writeFileSync(join(dir, "a.txt"), "a\n");
  git(dir, "add", ".");
  git(dir, "commit", "-q", "-m", "base");
  const base = git(dir, "rev-parse", "HEAD");
  const commit = (file) => {
    writeFileSync(join(dir, file), `${file}\n`);
    git(dir, "add", ".");
    git(dir, "commit", "-q", "-m", file);
    return git(dir, "rev-parse", "HEAD");
  };
  if (shape === "in_sync") git(dir, "update-ref", "refs/remotes/origin/main", base);
  if (shape === "ahead") { commit("b.txt"); commit("c.txt"); git(dir, "update-ref", "refs/remotes/origin/main", base); }
  if (shape === "behind") {
    const remote = commit("r.txt");
    git(dir, "reset", "-q", "--hard", base);
    git(dir, "update-ref", "refs/remotes/origin/main", remote);
  }
  if (shape === "diverged") {
    const remote = commit("r.txt");
    git(dir, "reset", "-q", "--hard", base);
    commit("l.txt");
    git(dir, "update-ref", "refs/remotes/origin/main", remote);
  }
  return dir;
}
const divergenceRepositories = [
  { repository: "LUDIARS/InSync", rootPath: checkout("in-sync", "in_sync") },
  { repository: "LUDIARS/Ahead", rootPath: checkout("ahead", "ahead"), baseRef: "main" },
  { repository: "LUDIARS/Behind", rootPath: checkout("behind", "behind") },
  { repository: "LUDIARS/Diverged-with-a-long-repository-name", rootPath: checkout("diverged", "diverged") },
  { repository: "LUDIARS/NoRemote", rootPath: checkout("no-remote", "none") },
  { repository: "LUDIARS/Missing", rootPath: join(work, "repos", "missing") },
  { repository: "LUDIARS/BadRef", rootPath: join(work, "repos", "in-sync"), baseRef: "../evil" },
];

// Checkouts for `guard-push` (the managed pre-push hook). The fake secrets are assembled here so
// this file itself holds none; they are made up and match the leakage patterns only by shape.
const fakeToken = ["gh", "p_", "Z".repeat(36)].join("");
const fakeAwsKey = ["AK", "IA", "Q".repeat(16)].join("");
function pushCheckout() {
  const dir = join(work, "repos", "push");
  mkdirSync(dir, { recursive: true });
  git(dir, "init", "-q", "-b", "main");
  const commit = (file, content, message = file) => {
    writeFileSync(join(dir, file), content);
    git(dir, "add", ".");
    git(dir, "commit", "-q", "-m", message);
    return git(dir, "rev-parse", "HEAD");
  };
  const base = commit("a.txt", "a\n", "base");
  const clean = commit("b.txt", "b\n", "clean change");
  const leak = commit("c.txt", `token = "${fakeToken}"\n`, "add config");
  const messageLeak = commit("d.txt", "d\n", `note\n\nkey ${fakeAwsKey} for the demo`);
  const term = commit("e.txt", "e\n", "Prepare Projectcodename launch");
  const afterLeak = commit("f.txt", "f\n", "after");
  git(dir, "remote", "add", "origin", "git@github.com:LUDIARS/Sample.git");
  git(dir, "remote", "add", "mirror", "ssh://git@Mirror.Example.com:0022/LUDIARS/./x/../Sample.git/");
  git(dir, "remote", "add", "odd@name", "https://example.invalid/bad.git");
  git(dir, "update-ref", "refs/remotes/origin/main", base);
  git(dir, "update-ref", "refs/remotes/mirror/main", term);
  return { dir, base, clean, leak, messageLeak, term, afterLeak };
}
const push = pushCheckout();
const zero = "0".repeat(40);
const pushRepositories = [
  { repository: "LUDIARS/Sample", rootPath: `${push.dir}/`, baseRef: "main" },
  { repository: "Example/Tool", rootPath: "/srv/repos/tool", workflow: "github" },
];
const githubPushRepositories = [{ repository: "Example/Tool", rootPath: push.dir, baseRef: "main", workflow: "github" }];
const termsFile = join(work, "files-terms.json");
writeFileSync(termsFile, JSON.stringify({ keywords: ["projectcodename", { id: "t2", value: "Unused Term" }] }));
const enforcedTermsFile = join(work, "files-terms-enforced.json");
writeFileSync(enforcedTermsFile, JSON.stringify({ keywords: ["projectcodename"], enforcement: { mode: "enforce-except", exceptRepositories: ["other/*"] } }));
const exceptedTermsFile = join(work, "files-terms-excepted.json");
writeFileSync(exceptedTermsFile, JSON.stringify({ keywords: ["projectcodename"], enforcement: { mode: "enforce-except", exceptRepositories: ["ludiars/*"] } }));
const badTermsFile = join(work, "files-terms-bad.json");
writeFileSync(badTermsFile, "{ nope");
const line = (localRef, localSha, remoteRef, remoteSha) => `${localRef} ${localSha} ${remoteRef} ${remoteSha}\n`;

// `release` finds the service port in the Excubitor catalog above the current directory.
mkdirSync(join(work, "Excubitor", "catalog"), { recursive: true });
// The same catalog answers `version services`: a central services.yaml and a CRLF fragment.
writeFileSync(join(work, "Excubitor", "catalog", "services.yaml"), [
  "services:",
  "  - code: other",
  "    port: 1",
  "  - code: concordia",
  `    port: ${port}`,
  "  - code: revisor",
  "    name: Revisor",
  `    port: ${port}`,
  "    cwd: ${ARS_ROOT}/repos/version-ready",
  "    repo: LUDIARS/Revisor",
  "    project_code: Rv",
  "    health:",
  `      url: http://localhost:${port}/health/revisor`,
  "  - code: sample",
  "    name: \"Sample Service\"",
  "    port: '0x50'",
  "    cwd: ${ARS_ROOT}/repos/version-uninit/server/",
  "    repo: LUDIARS/Sample",
  "    health:",
  `      url: http://127.0.0.1:${port}/health/sample`,
  "      timeout_ms: 100",
  "  - code: sample-control",
  "    cwd: ${ARS_ROOT}/repos/version-invalid",
  "    repo: LUDIARS/Sample",
  "    health:",
  `      url: http://127.0.0.1:${port}/health/missing`,
  "  - code: down",
  "    port: 70000",
  "    health:",
  "      url: http://127.0.0.1:1/health",
  "  - code: weird",
  "    cwd: ${ARS_ROOT}/pkg-bad",
  "    health:",
  `      url: http://127.0.0.1:${port}/health/weird`,
  "  - code: nohealth",
  "    cwd: ${ARS_ROOT}/repos/version-ready/",
  "",
].join("\n"));
mkdirSync(join(work, "Fragment"));
writeFileSync(join(work, "Fragment", "excubitor.catalog.yaml"), [
  "services:",
  "  - code: private-svc",
  "    port: 9999",
  "    cwd: ${ARS_ROOT}/pkg",
  "    health:",
  `      url: http://127.0.0.1:${port}/health/private`,
  "  - code: revisor",
  "    port: 2",
  "",
].join("\r\n"));
mkdirSync(join(work, "pkg"));
writeFileSync(join(work, "pkg", "package.json"), JSON.stringify({ name: "pkg", version: "0.9.0" }));
mkdirSync(join(work, "pkg-bad"));
writeFileSync(join(work, "pkg-bad", "package.json"), "{ not json");

// Checkouts for `version show` / `version set`.
function versionCheckout(name, content, { track = true, skip = true } = {}) {
  const dir = join(work, "repos", `version-${name}`);
  mkdirSync(dir, { recursive: true });
  git(dir, "init", "-q", "-b", "main");
  writeFileSync(join(dir, "a.txt"), "a\n");
  if (content !== null) writeFileSync(join(dir, ".revisor-version"), content);
  if (track) {
    git(dir, "add", ".");
    git(dir, "commit", "-q", "-m", "base");
    if (skip) git(dir, "update-index", "--skip-worktree", "--", ".revisor-version");
  }
  return dir;
}
const versions = {
  ready: versionCheckout("ready", "1.2.3\n"),
  uninitialized: versionCheckout("uninit", "uninitialized\n"),
  notSkipped: versionCheckout("not-skipped", "1.0.0\n", { skip: false }),
  untracked: versionCheckout("untracked", "1.0.0\n", { track: false }),
  invalid: versionCheckout("invalid", " 01.2.3\n"),
  huge: versionCheckout("huge", "9007199254740992.0.0\n"),
  edge: versionCheckout("edge", "\t9007199254740991.0.0  \n"),
  setTarget: versionCheckout("set", "uninitialized\n", { skip: false }),
  deleted: versionCheckout("deleted", "1.0.0\n"),
};
rmSync(join(versions.deleted, ".revisor-version"));
writeFileSync(join(versions.ready, "package.json"), JSON.stringify({ version: "1.2.0" }));

const files = join(work, "files");
mkdirSync(files);
writeFileSync(join(files, "submit.json"), JSON.stringify({
  repository: "LUDIARS/Sample", title: "ファイルからの投入", body: "## 実装内容\n\n- 変更しました\n\n## 受け入れ条件\n\n- 確認できること\n", head_ref: "feature/x", author: "local",
}));
writeFileSync(join(files, "submit-bad.json"), JSON.stringify({ repository: "LUDIARS/Sample", title: "", head_ref: "feature/x" }));
writeFileSync(join(files, "body.md"), "## 実装内容\n\n- 変更しました\n\n## 受け入れ条件\n\n- 確認できること\n");
writeFileSync(join(files, "register.json"), JSON.stringify({
  repository: "LUDIARS/Sample", root_path: "/srv/repos/sample", base_ref: "main",
  test_cases: [{ name: "unit", command: "node" }],
}));
writeFileSync(join(files, "not-json.json"), "{ nope");
writeFileSync(join(files, "zero.json"), "0");
writeFileSync(join(files, "string.json"), "\"text\"");

const ok = (body) => [200, body];

// Checkouts for `push` (the branch push). Example/Tool uses the GitHub workflow, so the push goes
// with the environment's own Git credentials to origin; the case environment rewrites that origin
// (url.<bare>.pushInsteadOf) to a local bare repository, so nothing leaves the machine.
const toolOrigin = "https://github.com/Example/Tool.git";
const toolSshOrigin = "ssh://git@github.com/Example/Tool.git";
function branchCheckout(name, origin) {
  const dir = join(work, "repos", name);
  mkdirSync(dir, { recursive: true });
  git(dir, "init", "-q", "-b", "main");
  writeFileSync(join(dir, "a.txt"), "a\n");
  git(dir, "add", ".");
  git(dir, "commit", "-q", "-m", "base");
  git(dir, "checkout", "-q", "-b", "feat/x");
  writeFileSync(join(dir, "b.txt"), "b\n");
  git(dir, "add", ".");
  git(dir, "commit", "-q", "-m", "feature");
  if (origin) git(dir, "remote", "add", "origin", origin);
  return dir;
}
const branchRepo = branchCheckout("branch", toolOrigin);
const sshBranchRepo = branchCheckout("branch-ssh", toolSshOrigin);
const portBranchRepo = branchCheckout("branch-port", "ssh://git@github.com:22/Example/Tool.git");
const otherOriginRepo = branchCheckout("branch-other", "https://example.invalid/Example/Tool.git");
const noOriginRepo = branchCheckout("branch-none", null);
// A pre-push hook that refuses and reports the authorization flags the push carried.
const hookRepo = branchCheckout("branch-hook", toolOrigin);
writeFileSync(join(hookRepo, ".git", "hooks", "pre-push"),
  "#!/bin/sh\necho \"flags:$REVISOR_BRANCH_PUBLISHING:$REVISOR_PUBLISHING:$ALLOW_MAIN_PUSH:$GIT_TERMINAL_PROMPT\" >&2\nexit 1\n", { mode: 0o755 });
const worktree = join(work, "repos", "branch-worktree");
git(branchRepo, "worktree", "add", "-q", "-b", "wt-branch", worktree, "feat/x");
const detached = join(work, "repos", "branch-detached");
git(branchRepo, "worktree", "add", "-q", "--detach", detached, "main");
git(branchRepo, "checkout", "-q", "main");
const bare = join(work, "remotes", "tool.git");
mkdirSync(bare, { recursive: true });
git(bare, "init", "-q", "--bare");
const insteadOf = (from, to = bare) => ({ GIT_CONFIG_COUNT: "1", GIT_CONFIG_KEY_0: `url.${to}.pushInsteadOf`, GIT_CONFIG_VALUE_0: from });
const toolRegistration = (dir, extra = {}) => ({ "GET /v1/repositories": ok({ repositories: [
  { repository: "Other/Thing", rootPath: "/srv/other" },
  { repository: "Example/Tool", rootPath: dir, baseRef: "main", workflow: "github", ...extra },
] }) });

// Checkouts for `push --handoff`. Cc is the fake API too (concordia in the catalog above).
const handoffRepo = join(work, "repos", "handoff");
mkdirSync(handoffRepo, { recursive: true });
git(handoffRepo, "init", "-q", "-b", "main");
writeFileSync(join(handoffRepo, "a.txt"), "a\n");
git(handoffRepo, "add", ".");
git(handoffRepo, "commit", "-q", "-m", "base");
const handoffBase = git(handoffRepo, "rev-parse", "HEAD");
writeFileSync(join(handoffRepo, "b.txt"), "b\n");
git(handoffRepo, "add", ".");
git(handoffRepo, "commit", "-q", "-m", "rewritten");
const handoffHead = git(handoffRepo, "rev-parse", "HEAD");
git(handoffRepo, "tag", "-a", "-m", "release", "v1.0.0", handoffHead);
git(handoffRepo, "tag", "-a", "-m", "release", "v9.9.9", handoffHead);
const handoffTag = git(handoffRepo, "rev-parse", "refs/tags/v1.0.0");
const handoffOtherTag = git(handoffRepo, "rev-parse", "refs/tags/v9.9.9");
git(handoffRepo, "remote", "add", "origin", "https://github.com/LUDIARS/Sample.git");
const scpHandoffRepo = join(work, "repos", "handoff-scp");
git(work, "clone", "-q", handoffRepo, scpHandoffRepo);
git(scpHandoffRepo, "remote", "set-url", "origin", "git@github.com:LUDIARS/Sample.git");
const handoffId = "0b6f3c1e-2d4a-4c5b-9e8f-1a2b3c4d5e6f";
const handoff = (extra = {}) => ({
  id: handoffId,
  repository: "LUDIARS/Sample",
  cwd: handoffRepo,
  reason: "履歴の差し替え (承認済み)",
  updates: [{ ref: "refs/heads/main", oldSha: handoffBase, newSha: handoffHead }],
  ...extra,
});
const handoffFile = (name, value) => {
  const path = join(files, `handoff-${name}.json`);
  writeFileSync(path, typeof value === "string" || Buffer.isBuffer(value) ? value : JSON.stringify(value));
  return path;
};
const handoffFiles = {
  valid: handoffFile("valid", handoff()),
  tag: handoffFile("tag", handoff({ updates: [
    { ref: "refs/heads/main", oldSha: handoffBase, newSha: handoffHead },
    { ref: "refs/tags/v1.0.0", oldSha: zero, newSha: handoffTag },
  ] })),
  wrongTag: handoffFile("wrong-tag", handoff({ updates: [{ ref: "refs/tags/v1.0.0", oldSha: zero, newSha: handoffOtherTag }] })),
  tagOnBranch: handoffFile("tag-on-branch", handoff({ updates: [{ ref: "refs/heads/main", oldSha: handoffBase, newSha: handoffTag }] })),
  missingObject: handoffFile("missing-object", handoff({ updates: [{ ref: "refs/heads/main", oldSha: handoffBase, newSha: "1".repeat(40) }] })),
  scp: handoffFile("scp", handoff({ cwd: scpHandoffRepo })),
  dotted: handoffFile("dotted", handoff({ cwd: `${handoffRepo}/./x/..` })),
  bom: handoffFile("bom", `﻿${JSON.stringify(handoff())}`),
  extraKey: handoffFile("extra-key", { ...handoff(), note: "x" }),
  missingKey: handoffFile("missing-key", (({ reason, ...rest }) => rest)(handoff())),
  array: handoffFile("array", [handoff()]),
  nullValue: handoffFile("null", "null"),
  badId: handoffFile("bad-id", handoff({ id: "0B6F3C1E-2D4A-4C5B-9E8F-1A2B3C4D5E6F" })),
  dotRepo: handoffFile("dot-repo", handoff({ repository: "LUDIARS/.." })),
  relativeCwd: handoffFile("relative-cwd", handoff({ cwd: "repos/handoff" })),
  blankReason: handoffFile("blank-reason", handoff({ reason: " 　\n" })),
  longReason: handoffFile("long-reason", handoff({ reason: "x".repeat(4001) })),
  noUpdates: handoffFile("no-updates", handoff({ updates: [] })),
  manyUpdates: handoffFile("many-updates", handoff({ updates: Array.from({ length: 33 }, (_, i) => ({ ref: `refs/heads/b${i}`, oldSha: zero, newSha: handoffHead })) })),
  updateKeys: handoffFile("update-keys", handoff({ updates: [{ ref: "refs/heads/main", oldSha: handoffBase }] })),
  dotRef: handoffFile("dot-ref", handoff({ updates: [{ ref: "refs/heads/.hidden", oldSha: zero, newSha: handoffHead }] })),
  lockRef: handoffFile("lock-ref", handoff({ updates: [{ ref: "refs/heads/x.lock/y", oldSha: zero, newSha: handoffHead }] })),
  otherRef: handoffFile("other-ref", handoff({ updates: [{ ref: "refs/notes/x", oldSha: zero, newSha: handoffHead }] })),
  duplicate: handoffFile("duplicate", handoff({ updates: [
    { ref: "refs/heads/main", oldSha: handoffBase, newSha: handoffHead },
    { ref: "refs/heads/main", oldSha: zero, newSha: handoffHead },
  ] })),
  deleting: handoffFile("deleting", handoff({ updates: [{ ref: "refs/heads/main", oldSha: handoffBase, newSha: zero }] })),
  same: handoffFile("same", handoff({ updates: [{ ref: "refs/heads/main", oldSha: handoffHead, newSha: handoffHead }] })),
  upperSha: handoffFile("upper-sha", handoff({ updates: [{ ref: "refs/heads/main", oldSha: handoffBase.toUpperCase(), newSha: handoffHead }] })),
  invalidUtf8: handoffFile("invalid-utf8", Buffer.from([0x7b, 0xff, 0x7d])),
  notJson: handoffFile("not-json", "{ nope"),
  large: handoffFile("large", " ".repeat(65537)),
};
const handoffDigest = (value, sessionId = "sess-1") => createHash("sha256")
  .update(JSON.stringify({ handoff: { ...value, cwd: resolve(value.cwd) }, sessionId }), "utf8").digest("hex");
const handoffRegistration = (extra = {}) => ({ "GET /v1/repositories": ok({ repositories: [
  { repository: "LUDIARS/Sample", rootPath: handoffRepo, baseRef: "main", ...extra },
] }) });
const ccSession = (extra = {}) => ({ "GET /v1/sessions/sess-1": ok({ session: {
  status: "active", repo_path: `${handoffRepo}/`, branch: "main", repo_origin: "HTTPS://github.com/LUDIARS/Sample.git", ...extra,
} }) });
const approved = { "POST /v1/sessions/sess-1/push-check": ok({ allowed: true, reason: "WARNING approved for this push only; existing Git hooks still apply" }) };
const ledgerRoutes = {
  "POST /v1/push-handoffs": ok({ created: true }),
  [`POST /v1/push-handoffs/${handoffId}/transition`]: ok({}),
};
const recorded = (row) => ({ [`GET /v1/push-handoffs/${handoffId}`]: ok({ handoff: row }) });
const row = (extra = {}) => ({
  id: handoffId, digest: handoffDigest(handoff()), document: handoff(), session_id: "sess-1",
  status: "awaiting_approval", detail: {}, updated_at: "2026-12-14T00:00:00.000Z", ...extra,
});

const listRoutes = { "GET /v1/local-prs?view=full": ok({ pullRequests: prs }) };
const one = (n, extra) => ({ [`GET /v1/local-prs/number/${n}`]: ok({ pullRequest: pr(n, extra) }) });
const prAction = (n, action, response) => ({ [`POST /v1/local-prs/${encodeURIComponent(`lpr_${n}/a b`)}/${action}`]: response });

const cases = [
  { name: "help", argv: [] },
  { name: "help word", argv: ["help"] },
  { name: "unknown", argv: ["frobnicate", "now"] },
  { name: "pr without action", argv: ["pr"] },
  { name: "pr unknown action", argv: ["pr", "frob"] },
  { name: "run-worker by hand", argv: ["run-worker"] },

  { name: "pr list", argv: ["pr", "list"], routes: listRoutes },
  { name: "pr list json", argv: ["pr", "list", "--json"], routes: listRoutes },
  { name: "pr list repository", argv: ["pr", "list", "--repository", "LUDIARS/Other"], routes: listRoutes },
  { name: "pr list repository empty", argv: ["pr", "list", "--repository", ""], routes: listRoutes },
  { name: "pr list empty", argv: ["pr", "list"], routes: { "GET /v1/local-prs?view=full": ok({ pullRequests: [] }) } },
  { name: "pr list missing key", argv: ["pr", "list"], routes: { "GET /v1/local-prs?view=full": ok({}) } },
  { name: "pr list not array", argv: ["pr", "list"], routes: { "GET /v1/local-prs?view=full": ok({ pullRequests: "x" }) } },
  { name: "pr list null body", argv: ["pr", "list"], routes: { "GET /v1/local-prs?view=full": ok(null) } },
  { name: "pr list empty body", argv: ["pr", "list"], routes: { "GET /v1/local-prs?view=full": [200, ""] } },
  { name: "pr list null entry", argv: ["pr", "list", "--repository", "x"], routes: { "GET /v1/local-prs?view=full": ok({ pullRequests: [null] }) } },
  { name: "pr list non-JSON", argv: ["pr", "list"], routes: { "GET /v1/local-prs?view=full": [200, "<html>"] } },
  { name: "pr list 500 message", argv: ["pr", "list"], routes: { "GET /v1/local-prs?view=full": [500, { error: { message: "壊れた" } }] } },
  { name: "pr list 503 string", argv: ["pr", "list"], routes: { "GET /v1/local-prs?view=full": [503, { error: "busy" }] } },
  { name: "pr list 502 plain", argv: ["pr", "list"], routes: { "GET /v1/local-prs?view=full": [502, "bad gateway"] } },

  { name: "pr show", argv: ["pr", "show", "7"], routes: one(7) },
  { name: "pr show json", argv: ["pr", "show", "7", "--json"], routes: one(7) },
  { name: "pr show spaced", argv: ["pr", "show", " 7 "], routes: one(7) },
  { name: "pr show hex", argv: ["pr", "show", "0x10"], routes: one(16) },
  { name: "pr show exponent", argv: ["pr", "show", "1e1"], routes: one(10) },
  { name: "pr show negative zero", argv: ["pr", "show", "-0"], routes: one(0) },
  { name: "pr show fraction", argv: ["pr", "show", "1.5"] },
  { name: "pr show word", argv: ["pr", "show", "abc"] },
  { name: "pr show missing", argv: ["pr", "show"] },
  { name: "pr show empty", argv: ["pr", "show", ""], routes: one(0) },
  { name: "pr show 404", argv: ["pr", "show", "99"], routes: { "GET /v1/local-prs/number/99": [404, { error: "not found" }] } },
  { name: "pr show undefined pr", argv: ["pr", "show", "8"], routes: { "GET /v1/local-prs/number/8": ok({}) } },
  { name: "pr show undefined pr json", argv: ["pr", "show", "8", "--json"], routes: { "GET /v1/local-prs/number/8": ok({}) } },
  { name: "pr show null pr", argv: ["pr", "show", "8"], routes: { "GET /v1/local-prs/number/8": ok({ pullRequest: null }) } },

  { name: "pr submit args", argv: ["pr", "submit", "--repository", "LUDIARS/Sample", "--head-ref", "feature/a", "--title", "日本語のタイトル", "--body-file", "{files}/body.md", "--fast-lane", "--session-id", "s-1"],
    routes: { "POST /v1/local-prs": ok({ pullRequest: pr(11) }) } },
  { name: "pr submit args json", argv: ["pr", "submit", "--repository", "LUDIARS/Sample", "--head-ref", "feature/a", "--title", "日本語", "--body-file", "{files}/body.md", "--base-ref", "develop", "--author", "", "--json"],
    routes: { "POST /v1/local-prs": ok({ pullRequest: pr(11) }) } },
  { name: "pr submit json-file", argv: ["pr", "submit", "--json-file", "{files}/submit.json"], routes: { "POST /v1/local-prs": ok({ pullRequest: pr(12) }) } },
  { name: "pr submit json-stdin", argv: ["pr", "submit", "--json-stdin"], input: readFileSync(join(files, "submit.json"), "utf8"),
    routes: { "POST /v1/local-prs": ok({ pullRequest: pr(13) }) } },
  { name: "pr submit invalid", argv: ["pr", "submit", "--json-file", "{files}/submit-bad.json"] },
  { name: "pr submit missing title", argv: ["pr", "submit", "--repository", "LUDIARS/Sample", "--head-ref", "feature/a"] },
  { name: "pr submit missing file", argv: ["pr", "submit", "--json-file", "{files}/nope.json"] },
  { name: "pr submit body-file missing", argv: ["pr", "submit", "--repository", "LUDIARS/Sample", "--head-ref", "f", "--title", "t", "--body-file", "{files}/nope.md"] },
  { name: "pr submit zero body", argv: ["pr", "submit", "--json-file", "{files}/zero.json", "--repository", "LUDIARS/Sample", "--head-ref", "f", "--title", "題名", "--body-file", "{files}/body.md"],
    routes: { "POST /v1/local-prs": ok({ pullRequest: pr(14) }) } },
  // JSON.parse's SyntaxError wording is V8's own; the native parser words it differently
  // (spec/plan/native-migration.md, known differences). Only the exit code and the absence of output are compared.
  { name: "pr submit not JSON", argv: ["pr", "submit", "--json-file", "{files}/not-json.json"], known: "json-parse" },
  { name: "repo register bad notify", argv: ["repo", "register", "--json-file", "{files}/register.json", "--notify", "{x"], known: "json-parse" },
  { name: "pr submit 422", argv: ["pr", "submit", "--json-file", "{files}/submit.json"], routes: { "POST /v1/local-prs": [422, { error: "repository is not registered" }] } },
  { name: "pr submit null answer", argv: ["pr", "submit", "--json-file", "{files}/submit.json"], routes: { "POST /v1/local-prs": ok(null) } },
  { name: "pr submit no token", token: false, argv: ["pr", "submit", "--json-file", "{files}/submit.json"], routes: { "POST /v1/local-prs": ok({ pullRequest: pr(12) }) } },

  { name: "pr retry", argv: ["pr", "retry", "7"], routes: { ...one(7), ...prAction(7, "retry", ok({ pullRequest: pr(7, { status: "queued" }) })) } },
  { name: "pr retry force fast", argv: ["pr", "retry", "7", "--force", "--fast-lane", "--json"], routes: { ...one(7), ...prAction(7, "force-retry", ok({ pullRequest: pr(7) })) } },
  { name: "pr retry undefined pr", argv: ["pr", "retry", "8"], routes: { "GET /v1/local-prs/number/8": ok({}) } },
  { name: "pr fast-lane", argv: ["pr", "fast-lane", "7", "--session-id", "cc-1"], routes: { ...one(7), ...prAction(7, "fast-lane", ok({ pullRequest: pr(7) })) } },
  { name: "pr fast-lane no session", argv: ["pr", "fast-lane", "7"], routes: { ...one(7), ...prAction(7, "fast-lane", ok({ pullRequest: pr(7) })) } },
  { name: "pr close no reason", argv: ["pr", "close", "7"] },
  { name: "pr close blank reason", argv: ["pr", "close", "7", "--reason", "   "] },
  { name: "pr close", argv: ["pr", "close", "7", "--reason", "不要になった"], routes: { ...one(7), ...prAction(7, "close", ok({ pullRequest: pr(7, { status: "closed" }) })) } },
  { name: "pr merge", argv: ["pr", "merge", "7"], routes: { ...one(7), ...prAction(7, "merge", ok({ pullRequest: pr(7, { status: "merged", mergeCommitSha: "abc123" }) })) } },
  { name: "pr merge deferred", argv: ["pr", "merge", "7", "--defer-push"], routes: { ...one(7), ...prAction(7, "merge", ok({ pullRequest: pr(7, { status: "merged", mergeCommitSha: "abc123", publication: "deferred" }) })) } },
  { name: "pr merge bypass no reason", argv: ["pr", "merge", "7", "--bypass"] },
  { name: "pr merge bypass", argv: ["pr", "merge", "7", "--bypass", "--reason", "緊急", "--json"], routes: { ...one(7), ...prAction(7, "bypass-merge", ok({ pullRequest: pr(7, { status: "merged" }) })) } },
  { name: "pr merge 409", argv: ["pr", "merge", "7"], routes: { ...one(7), ...prAction(7, "merge", [409, { error: { message: "not mergeable" } }]) } },
  { name: "pr unsynced", argv: ["pr", "unsynced"], routes: listRoutes },
  { name: "pr unsynced repository", argv: ["pr", "unsynced", "--repository", "LUDIARS/Other", "--json"], routes: listRoutes },
  { name: "pr unsynced none", argv: ["pr", "unsynced", "--repository", "Nobody/None"], routes: listRoutes },
  { name: "pr bypassed", argv: ["pr", "bypassed"], routes: listRoutes },
  { name: "pr bypassed all", argv: ["pr", "bypassed", "--all"], routes: listRoutes },
  { name: "pr bypass-reviewed not bypassed", argv: ["pr", "bypass-reviewed", "7"], routes: one(7) },
  { name: "pr bypass-reviewed", argv: ["pr", "bypass-reviewed", "4", "--note", "見た"],
    routes: { ...one(4, { bypassMerge: { at: "x", reason: "y" } }), ...prAction(4, "bypass-reviewed", ok({ pullRequest: pr(4) })) } },

  { name: "repo register", argv: ["repo", "register", "--json-file", "{files}/register.json"], routes: { "POST /v1/repositories": ok({ repository: repositories[0] }) } },
  { name: "repo register notify", argv: ["repo", "register", "--json-file", "{files}/register.json", "--notify", "{\"release\":[\"discord:dev\"]}", "--json"],
    routes: { "POST /v1/repositories": ok({ repository: repositories[0] }) } },
  { name: "repo register no body", argv: ["repo", "register"] },
  { name: "repo register zero", argv: ["repo", "register", "--json-file", "{files}/zero.json"] },
  { name: "repo register string notify", argv: ["repo", "register", "--json-file", "{files}/string.json", "--notify", "1"] },
  { name: "repo register 400", argv: ["repo", "register", "--json-file", "{files}/register.json"], routes: { "POST /v1/repositories": [400, { error: "bad" }] } },
  { name: "repo list", argv: ["repo", "list"], routes: { "GET /v1/repositories": ok({ repositories }) } },
  { name: "repo list org workflows", argv: ["repo", "list"], env: { REVISOR_ORG_WORKFLOWS: "other=github; Unused=revisor" }, routes: { "GET /v1/repositories": ok({ repositories }) } },
  { name: "repo list bad org workflows", argv: ["repo", "list"], env: { REVISOR_ORG_WORKFLOWS: "other" }, routes: { "GET /v1/repositories": ok({ repositories }) } },
  { name: "repo list bad org name", argv: ["repo", "list"], env: { REVISOR_ORG_WORKFLOWS: "o!=github" }, routes: { "GET /v1/repositories": ok({ repositories }) } },
  { name: "repo list bad workflow", argv: ["repo", "list"], env: { REVISOR_ORG_WORKFLOWS: "other=svn" }, routes: { "GET /v1/repositories": ok({ repositories }) } },
  { name: "repo list explicit bad", argv: ["repo", "list"], routes: { "GET /v1/repositories": ok({ repositories: [{ repository: "A/B", workflow: "svn" }] }) } },
  { name: "repo list json", argv: ["repo", "list", "--json"], routes: { "GET /v1/repositories": ok({ repositories }) } },
  { name: "repo list empty", argv: ["repo", "list"], routes: { "GET /v1/repositories": ok({}) } },
  { name: "repo divergence", argv: ["repo", "divergence"], routes: { "GET /v1/repositories": ok({ repositories: divergenceRepositories }) } },
  { name: "repo divergence all", argv: ["repo", "divergence", "--all"], routes: { "GET /v1/repositories": ok({ repositories: divergenceRepositories }) } },
  { name: "repo divergence all json", argv: ["repo", "divergence", "--all", "--json"], routes: { "GET /v1/repositories": ok({ repositories: divergenceRepositories }) } },
  { name: "repo divergence one", argv: ["repo", "divergence", "--repository", "LUDIARS/InSync"], routes: { "GET /v1/repositories": ok({ repositories: divergenceRepositories }) } },
  { name: "repo set-workflow", argv: ["repo", "set-workflow", "LUDIARS/Sample", "github"],
    routes: { "PATCH /v1/repositories/LUDIARS%2FSample/workflow": ok({ repository: { ...repositories[0], workflow: "github" } }) } },
  { name: "repo set-workflow missing", argv: ["repo", "set-workflow"] },
  { name: "repo set-workflow bad", argv: ["repo", "set-workflow", "LUDIARS/Sample", "svn"] },
  { name: "repo set-workflow 404", argv: ["repo", "set-workflow", "Nobody/None", "revisor"], routes: { "PATCH /v1/repositories/Nobody%2FNone/workflow": [404, { error: "x" }] } },

  { name: "queue status", argv: ["queue", "status"], routes: { "GET /v1/review-work": ok({ reviewQueue: { queued: 2, running: 1, lanes: { standard: 2 }, jobs: [{}, {}, {}] } }) } },
  { name: "queue status json", argv: ["queue", "status", "--json"], routes: { "GET /v1/review-work": ok({ reviewQueue: { queued: 2, running: 1, jobs: [] } }) } },
  { name: "queue status no jobs", argv: ["queue", "status"], routes: { "GET /v1/review-work": ok({ reviewQueue: { queued: 0, running: 0 } }) } },
  { name: "queue status no queue", argv: ["queue", "status"], routes: { "GET /v1/review-work": ok({}) } },
  { name: "publish-pending", argv: ["publish-pending", "--repository", "LUDIARS/Sample"], routes: { "POST /v1/publish-pending": ok({ summary: {
    pending: 3, published: 1, skipped: 1, failed: 1,
    entries: [
      { status: "published", repository: "LUDIARS/Sample", number: 4, mergeCommitSha: "aaa" },
      { status: "skipped", repository: "LUDIARS/Sample", number: null, mergeCommitSha: "bbb", reason: "App 未導入" },
      { status: "failed", repository: "LUDIARS/Sample", mergeCommitSha: "ccc", reason: "" },
    ] } }) } },
  { name: "publish-pending no entries", argv: ["publish-pending"], routes: { "POST /v1/publish-pending": ok({ summary: { pending: 0 } }) } },
  { name: "publish-pending named", argv: ["publish-pending", "now"] },
  { name: "sweep", argv: ["sweep"], routes: { "POST /v1/sweep": ok({ summary: { attempted: 3, merged: 2, failed: 1 } }) } },
  { name: "sweep json", argv: ["sweep", "--json"], routes: { "POST /v1/sweep": ok({ summary: { attempted: 0, merged: 0, failed: 0 } }) } },
  { name: "server down", argv: ["queue", "status"], env: { REVISOR_PORT: "1" } },
  { name: "bad injected port", argv: ["queue", "status"], env: { REVISOR_PORT: "70000" } },

  { name: "config path", argv: ["config", "path"], config: true },
  { name: "config path extra", argv: ["config", "path", "x"], config: true },
  { name: "github-app status none", argv: ["config", "github-app", "status"], config: true },
  { name: "discord status none", argv: ["config", "discord-webhook", "status"], config: true },
  { name: "discord set no stdin flag", argv: ["config", "discord-webhook", "set"], config: true },
  { name: "discord set", argv: ["config", "discord-webhook", "set", "--stdin"], input: "https://discord.com/api/webhooks/123/token-value\n", config: true,
    after: [["config", "discord-webhook", "status"]], secret: ["discordWebhookUrl"] },
  { name: "discord set invalid", argv: ["config", "discord-webhook", "set", "--stdin"], input: "https://example.com/x", config: true },
  { name: "discord remove", argv: ["config", "discord-webhook", "remove"], config: true, after: [["config", "discord-webhook", "status"]] },
  { name: "github-app set", argv: ["config", "github-app", "set", "--app-id", "12345", "--private-key-stdin"], config: true,
    input: "-----BEGIN RSA PRIVATE KEY-----\nMIIBOgIBAAJBAKj34GkxFhD90vcNLYLInFEX6Ppy1tPf9Cnzj4p4WGeKLs1Pt8Qu\n-----END RSA PRIVATE KEY-----\n",
    after: [["config", "github-app", "status"]], secret: ["githubAppCredentials"] },
  { name: "github-app set bad id", argv: ["config", "github-app", "set", "--app-id", "0", "--private-key-stdin"], config: true, input: "x" },
  { name: "github-app set bad key", argv: ["config", "github-app", "set", "--app-id", "7", "--private-key-stdin"], config: true, input: "not a key" },
  { name: "github-app set missing", argv: ["config", "github-app", "set", "--private-key-stdin"], config: true },
  { name: "github-app remove", argv: ["config", "github-app", "remove"], config: true, after: [["config", "github-app", "status"]] },
  { name: "secret set", argv: ["secret", "set", "webhook.team", "https://hooks.slack.com/services/T0/B0/xyz"], config: true, secret: ["webhook.team"] },
  { name: "secret set bad name", argv: ["secret", "set", "team", "https://hooks.slack.com/services/T0/B0/xyz"], config: true },
  { name: "secret set bad url", argv: ["secret", "set", "webhook.team", "https://example.com/"], config: true },
  { name: "secret set missing", argv: ["secret", "set", "webhook.team"], config: true },
];

const guardRoutes = (repos = pushRepositories, answer = ok({})) => ({
  "GET /v1/repositories": ok({ repositories: repos }),
  "POST /v1/repositories/LUDIARS%2FSample/push-guard": answer,
  "POST /v1/repositories/Example%2FTool/push-guard": answer,
});
const guard = (...rest) => ["guard-push", "--repo", push.dir, "--state", "/tmp/state.json", ...rest];
cases.push(
  { name: "guard-push no repo", argv: ["guard-push"] },
  { name: "guard-push unregistered", argv: ["guard-push", "--repo", "/srv/nowhere"], routes: guardRoutes() },
  { name: "guard-push list not array", argv: guard(), routes: { "GET /v1/repositories": ok({ repositories: {} }) } },
  { name: "guard-push branch blocked", argv: guard("origin", "git@github.com:LUDIARS/Sample.git"),
    input: line("refs/heads/feature", push.clean, "refs/heads/feature", zero) + line("refs/heads/other", push.clean, "refs/heads/other", push.base), routes: guardRoutes() },
  { name: "guard-push branch delete", argv: guard(), input: line("(delete)", zero, "refs/heads/feature", push.base), routes: guardRoutes() },
  { name: "guard-push empty input", argv: guard(), input: "\n\n  \n", routes: guardRoutes() },
  { name: "guard-push short line", argv: guard(), input: `refs/heads/main ${push.clean}\n`, routes: guardRoutes() },
  { name: "guard-push branch allowed", argv: guard(), env: { REVISOR_BRANCH_PUBLISHING: "1" },
    input: line("refs/heads/feature", push.clean, "refs/heads/feature", push.base), routes: guardRoutes() },
  { name: "guard-push main needs publication", argv: guard(), input: line("refs/heads/main", push.clean, "refs/heads/main", push.base), routes: guardRoutes() },
  { name: "guard-push tag needs publication", argv: guard(), input: line("refs/tags/v1", push.clean, "refs/tags/v1", zero), routes: guardRoutes() },
  { name: "guard-push main clean", argv: guard(), env: { REVISOR_PUBLISHING: "1" },
    input: `  refs/heads/main\t${push.clean}   refs/heads/main ${push.base}  \r\n`, routes: guardRoutes() },
  { name: "guard-push main leak", argv: guard(), env: { REVISOR_PUBLISHING: "1" },
    input: line("refs/heads/main", push.messageLeak, "refs/heads/main", push.clean), routes: guardRoutes() },
  { name: "guard-push new ref whole history", argv: guard(), env: { REVISOR_PUBLISHING: "1" },
    input: line("refs/heads/main", push.afterLeak, "refs/heads/main", zero), routes: guardRoutes() },
  { name: "guard-push new ref origin", argv: guard("origin", "git@github.com:LUDIARS/Sample.git"), env: { REVISOR_PUBLISHING: "1" },
    input: line("refs/heads/main", push.afterLeak, "refs/heads/main", zero), routes: guardRoutes() },
  { name: "guard-push new ref mirror by url", argv: guard("ssh://Mirror.example.com:22/ludiars/sample", "ssh://git@mirror.example.com:22/LUDIARS/Sample.git"), env: { REVISOR_PUBLISHING: "1" },
    input: line("refs/heads/main", push.afterLeak, "refs/heads/main", zero), routes: guardRoutes() },
  { name: "guard-push new ref unknown url", argv: guard("https://example.invalid/other.git"), env: { REVISOR_PUBLISHING: "1" },
    input: line("refs/heads/main", push.afterLeak, "refs/heads/main", zero), routes: guardRoutes() },
  { name: "guard-push confidential term", argv: guard(), env: { REVISOR_PUBLISHING: "1", REVISOR_CONFIDENTIAL_TERMS_FILE: termsFile },
    input: line("refs/heads/main", push.term, "refs/heads/main", push.messageLeak), routes: guardRoutes() },
  { name: "guard-push confidential term enforced", argv: guard(), env: { REVISOR_PUBLISHING: "1", REVISOR_CONFIDENTIAL_TERMS_FILE: enforcedTermsFile },
    input: line("refs/heads/main", push.term, "refs/heads/main", push.messageLeak), routes: guardRoutes() },
  { name: "guard-push confidential term excepted", argv: guard(), env: { REVISOR_PUBLISHING: "1", REVISOR_CONFIDENTIAL_TERMS_FILE: exceptedTermsFile },
    input: line("refs/heads/main", push.term, "refs/heads/main", push.messageLeak), routes: guardRoutes() },
  { name: "guard-push bad terms file", argv: guard(), env: { REVISOR_PUBLISHING: "1", REVISOR_CONFIDENTIAL_TERMS_FILE: badTermsFile },
    input: line("refs/heads/main", push.term, "refs/heads/main", push.messageLeak), routes: guardRoutes() },
  { name: "guard-push github workflow", argv: guard(), input: line("refs/heads/feature", push.leak, "refs/heads/feature", push.clean), routes: guardRoutes(githubPushRepositories) },
  { name: "guard-push bad sha", argv: guard(), env: { REVISOR_PUBLISHING: "1" }, input: line("refs/heads/main", "HEAD~1", "refs/heads/main", push.base), routes: guardRoutes() },
  { name: "guard-push record fails", argv: guard(), input: line("refs/heads/main", push.clean, "refs/heads/main", push.base), routes: guardRoutes(pushRepositories, [500, { error: "db" }]) },
  { name: "guard-push server down", argv: guard(), env: { REVISOR_PORT: "1" }, input: line("refs/heads/main", push.clean, "refs/heads/main", push.base) },
);

const release = (n, answer) => ({ "POST /v1/repositories/LUDIARS%2FSample/releases": answer });
const releaseArgs = ["release", "LUDIARS/Sample", "--kind", "minor", "--title", "版 1.3", "--notes-file", "{files}/body.md", "--expected-version", "1.3.0"];
const released = { release: { tag: "v1.3.0", repository: "LUDIARS/Sample", githubRelease: true, "1": "x" } };
cases.push(
  { name: "release", argv: releaseArgs, routes: release(0, ok(released)) },
  { name: "release json", argv: [...releaseArgs, "--json"], routes: release(0, ok(released)) },
  { name: "release tag only", argv: [...releaseArgs, "--no-github-release"], routes: release(0, ok({ release: { ...released.release, githubRelease: false } })) },
  { name: "release both flags", argv: [...releaseArgs, "--no-github-release", "--github-release"], routes: release(0, ok(released)) },
  { name: "release no repository", argv: ["release"] },
  { name: "release blank repository", argv: ["release", "  ", "--kind", "major"] },
  { name: "release bad kind", argv: ["release", "LUDIARS/Sample", "--kind", "patch"] },
  { name: "release no notes", argv: ["release", "LUDIARS/Sample", "--kind", "major", "--title", "t", "--expected-version", "2.0.0"] },
  { name: "release no version", argv: ["release", "LUDIARS/Sample", "--kind", "major", "--title", "t", "--notes-file", "{files}/body.md"] },
  { name: "release no title", argv: ["release", "LUDIARS/Sample", "--kind", "major", "--notes-file", "{files}/body.md", "--expected-version", "2.0.0"] },
  { name: "release notes missing", argv: ["release", "LUDIARS/Sample", "--kind", "major", "--title", "t", "--notes-file", "{files}/nope.md", "--expected-version", "2.0.0"] },
  { name: "release no token", token: false, argv: releaseArgs, routes: release(0, ok(released)) },
  { name: "release 409", argv: releaseArgs, routes: release(0, [409, { error: "version moved" }]) },
  { name: "release 500 plain", argv: releaseArgs, routes: release(0, [500, "oops"]) },
  { name: "release 400 object error", argv: releaseArgs, routes: release(0, [400, { error: { message: "x" } }]) },
  { name: "release 400 null", argv: releaseArgs, routes: release(0, [400, null]) },
  { name: "release ok non-JSON", argv: releaseArgs, routes: release(0, [200, "done"]) },
  { name: "release ok non-JSON json", argv: [...releaseArgs, "--json"], routes: release(0, [200, "done"]) },

  { name: "repo notify", argv: ["repo", "notify", "LUDIARS/Sample", "--release", "[\"discord:dev\"]"],
    routes: { "PATCH /v1/repositories/LUDIARS%2FSample/notify": ok({ repository: repositories[0] }) } },
  { name: "repo notify merged json", argv: ["repo", "notify", "LUDIARS/Sample", "--release", "[]", "--merged", "[\"webhook.team\"]", "--json"],
    routes: { "PATCH /v1/repositories/LUDIARS%2FSample/notify": ok({ repository: repositories[0] }) } },
  { name: "repo notify empty merged", argv: ["repo", "notify", "LUDIARS/Sample", "--release", "[]", "--merged", ""],
    routes: { "PATCH /v1/repositories/LUDIARS%2FSample/notify": ok({ repository: repositories[0] }) } },
  { name: "repo notify missing", argv: ["repo", "notify", "LUDIARS/Sample"] },
  { name: "repo notify no repository", argv: ["repo", "notify"] },
  { name: "repo notify bad json", argv: ["repo", "notify", "LUDIARS/Sample", "--release", "[x"], known: "json-parse" },
  { name: "repo notify 404", argv: ["repo", "notify", "Nobody/None", "--release", "[]"], routes: { "PATCH /v1/repositories/Nobody%2FNone/notify": [404, { error: "not registered" }] } },
  { name: "repo notify no repository answer", argv: ["repo", "notify", "LUDIARS/Sample", "--release", "[]"], routes: { "PATCH /v1/repositories/LUDIARS%2FSample/notify": ok({}) } },
  { name: "repo notify no repository answer json", argv: ["repo", "notify", "LUDIARS/Sample", "--release", "[]", "--json"], routes: { "PATCH /v1/repositories/LUDIARS%2FSample/notify": ok({}) } },

  { name: "version show", argv: ["version", "show", "--repo", versions.ready] },
  { name: "version show uninitialized", argv: ["version", "show", "--repo", versions.uninitialized] },
  { name: "version show not skipped", argv: ["version", "show", "--repo", versions.notSkipped] },
  { name: "version show untracked", argv: ["version", "show", "--repo", versions.untracked] },
  { name: "version show invalid", argv: ["version", "show", "--repo", versions.invalid] },
  { name: "version show huge", argv: ["version", "show", "--repo", versions.huge] },
  { name: "version show edge", argv: ["version", "show", "--repo", versions.edge] },
  { name: "version show deleted", argv: ["version", "show", "--repo", versions.deleted] },
  { name: "version show cwd", argv: ["version", "show"] },
  { name: "version show missing dir", argv: ["version", "show", "--repo", join(work, "repos", "nowhere")] },
  { name: "version set", argv: ["version", "set", "v2.0.1", "--repo", versions.setTarget] },
  { name: "version set bad", argv: ["version", "set", "2.0", "--repo", versions.setTarget] },
  { name: "version set vv", argv: ["version", "set", "vv2.0.1", "--repo", versions.setTarget] },
  { name: "version set missing", argv: ["version", "set", "--repo", versions.setTarget] },
  { name: "version set untracked", argv: ["version", "set", "1.0.0", "--repo", versions.untracked] },
  { name: "version set invalid file", argv: ["version", "set", "1.0.0", "--repo", versions.invalid] },
);

const serviceRepositories = [
  { repository: "LUDIARS/Revisor", rootPath: versions.ready },
  { repository: "LUDIARS/Sample", rootPath: versions.uninitialized },
  { repository: "LUDIARS/SampleServer", rootPath: `${versions.uninitialized}/server` },
  { repository: "LUDIARS/Invalid", rootPath: `${versions.invalid}/` },
];
const serviceRoutes = (repos = serviceRepositories) => ({
  "GET /v1/repositories": ok({ repositories: repos }),
  "GET /v1/repositories/LUDIARS%2FRevisor/release-state": ok({ releaseState: { version: { status: "ready", version: "1.2.3" }, latestReleaseTag: "v1.2.0", unreleasedCommitCount: 4 } }),
  "GET /v1/repositories/LUDIARS%2FSampleServer/release-state": [500, { error: "history" }],
  "GET /v1/repositories/LUDIARS%2FInvalid/release-state": ok({ releaseState: null }),
  "GET /health/revisor": ok({ status: "ok", version: "1.2.3" }),
  "GET /health/sample": [503, { status: "down" }],
  "GET /health/private": ok({ version: " 0.9.1 " }),
  "GET /health/weird": ok({ version: "x\u0001" }),
});
const allServices = ["revisor,sample", " Rv ", "LUDIARS/Sample", "private-svc", "down", "weird", "nohealth", "version-ready", "nobody", "revisor"];
cases.push(
  { name: "version services one", argv: ["version", "services", "revisor"], routes: serviceRoutes(), sortRequests: true },
  { name: "version services all", argv: ["version", "services", ...allServices], routes: serviceRoutes(), sortRequests: true },
  { name: "version services all json", argv: ["version", "services", ...allServices, "--json"], routes: serviceRoutes(), sortRequests: true },
  { name: "version services none", argv: ["version", "services", "--json", " , "], routes: serviceRoutes() },
  { name: "version services server down", argv: ["version", "services", "revisor", "sample"], env: { REVISOR_PORT: "1" }, routes: serviceRoutes(), sortRequests: true },
  { name: "version services server down json", argv: ["version", "services", "revisor", "--json"], env: { REVISOR_PORT: "1" }, routes: serviceRoutes(), sortRequests: true },
  { name: "version services other release state", argv: ["version", "services", "revisor", "--json"], sortRequests: true, routes: {
    ...serviceRoutes(),
    "GET /v1/repositories/LUDIARS%2FRevisor/release-state": ok({ releaseState: { version: { status: "ready" }, latestReleaseTag: "release-7", unreleasedCommitCount: 2.5 } }),
  } },
  { name: "version services tag only", argv: ["version", "services", "revisor"], sortRequests: true, routes: {
    ...serviceRoutes(),
    "GET /v1/repositories/LUDIARS%2FRevisor/release-state": ok({ releaseState: { version: { status: "uninitialized" }, latestReleaseTag: "v2.4.0", unreleasedCommitCount: 336 } }),
  } },
  { name: "version services list not array", argv: ["version", "services", "revisor"], routes: { ...serviceRoutes(), "GET /v1/repositories": ok({ repositories: {} }) }, sortRequests: true },
  { name: "version services list fails", argv: ["version", "services", "revisor"], routes: { ...serviceRoutes(), "GET /v1/repositories": [500, { error: "db" }] } },
);

// `push` (branch push) and `push --handoff`.
const pushBranchArgs = (dir, ...rest) => ["push", "--repo", dir, ...rest];
cases.push(
  { name: "push branch github", argv: pushBranchArgs(branchRepo, "--branch", "feat/x"), env: insteadOf(toolOrigin), routes: toolRegistration(branchRepo) },
  { name: "push branch renamed", argv: pushBranchArgs(branchRepo, "--branch", " feat/x ", "--remote-branch", "review/x", "--force-with-lease", "--actor", "sess-7"), env: insteadOf(toolOrigin), routes: toolRegistration(branchRepo) },
  { name: "push branch ssh origin", argv: pushBranchArgs(sshBranchRepo, "--branch", "feat/x", "--remote-branch", "ssh/x"), env: insteadOf(toolSshOrigin), routes: toolRegistration(sshBranchRepo) },
  { name: "push branch from worktree", argv: pushBranchArgs(worktree), env: insteadOf(toolOrigin), routes: toolRegistration(branchRepo) },
  { name: "push branch worktree root", argv: pushBranchArgs(worktree), env: insteadOf(toolOrigin), routes: toolRegistration(worktree) },
  { name: "push branch detached", argv: pushBranchArgs(detached), routes: toolRegistration(branchRepo) },
  { name: "push branch current main", argv: pushBranchArgs(branchRepo), routes: toolRegistration(branchRepo) },
  { name: "push branch to base", argv: pushBranchArgs(branchRepo, "--branch", "feat/x", "--remote-branch", "main"), routes: toolRegistration(branchRepo) },
  { name: "push branch dot-dot", argv: pushBranchArgs(branchRepo, "--branch", "a..b"), routes: toolRegistration(branchRepo) },
  { name: "push branch lock", argv: pushBranchArgs(branchRepo, "--branch", "feat/x", "--remote-branch", "x.lock"), routes: toolRegistration(branchRepo) },
  { name: "push branch dash", argv: pushBranchArgs(branchRepo, "--branch", "-x"), routes: toolRegistration(branchRepo) },
  { name: "push branch hidden", argv: pushBranchArgs(branchRepo, "--branch", "a/.b"), routes: toolRegistration(branchRepo) },
  { name: "push branch trailing slash", argv: pushBranchArgs(branchRepo, "--branch", "a/"), routes: toolRegistration(branchRepo) },
  { name: "push branch unknown", argv: pushBranchArgs(branchRepo, "--branch", "nope"), routes: toolRegistration(branchRepo) },
  { name: "push branch not registered", argv: pushBranchArgs(branchRepo, "--branch", "feat/x"), routes: { "GET /v1/repositories": ok({ repositories: [] }) } },
  { name: "push branch registry not array", argv: pushBranchArgs(worktree), routes: { "GET /v1/repositories": ok({ repositories: "x" }) } },
  { name: "push branch registry 500", argv: pushBranchArgs(branchRepo), routes: { "GET /v1/repositories": [500, { error: "db" }] } },
  { name: "push branch not a repository", argv: pushBranchArgs(files), routes: toolRegistration(branchRepo) },
  { name: "push branch other origin", argv: pushBranchArgs(otherOriginRepo, "--branch", "feat/x"), routes: toolRegistration(otherOriginRepo) },
  { name: "push branch origin port", argv: pushBranchArgs(portBranchRepo, "--branch", "feat/x"), routes: toolRegistration(portBranchRepo) },
  { name: "push branch no origin", argv: pushBranchArgs(noOriginRepo, "--branch", "feat/x"), routes: toolRegistration(noOriginRepo) },
  { name: "push branch push fails", argv: pushBranchArgs(branchRepo, "--branch", "feat/x"), env: insteadOf(toolOrigin, join(work, "remotes", "missing.git")), routes: toolRegistration(branchRepo) },
  { name: "push branch app workflow", argv: pushBranchArgs(branchRepo, "--branch", "feat/x"), routes: toolRegistration(branchRepo, { workflow: "revisor" }) },
  { name: "push branch org workflow", argv: pushBranchArgs(branchRepo, "--branch", "feat/x"), env: { ...insteadOf(toolOrigin), REVISOR_ORG_WORKFLOWS: "example=github" }, routes: toolRegistration(branchRepo, { workflow: undefined }) },
  { name: "push branch bad org workflows", argv: pushBranchArgs(branchRepo, "--branch", "feat/x"), env: { REVISOR_ORG_WORKFLOWS: "Example" }, routes: toolRegistration(branchRepo, { workflow: undefined }) },
  { name: "push branch bad workflow", argv: pushBranchArgs(branchRepo, "--branch", "feat/x"), routes: toolRegistration(branchRepo, { workflow: "other" }) },
  { name: "push branch publishing env", argv: pushBranchArgs(branchRepo, "--branch", "feat/x", "--remote-branch", "env/x"), env: { ...insteadOf(toolOrigin), REVISOR_PUBLISHING: "1", ALLOW_MAIN_PUSH: "1" }, routes: toolRegistration(branchRepo) },
  { name: "push branch hook flags", argv: pushBranchArgs(hookRepo, "--branch", "feat/x"), env: { ...insteadOf(toolOrigin), REVISOR_PUBLISHING: "1", ALLOW_MAIN_PUSH: "1" }, routes: toolRegistration(hookRepo) },
  { name: "push branch log dir", argv: pushBranchArgs(branchRepo, "--branch", "feat/x"), env: { ...insteadOf(toolOrigin), REVISOR_LOG_DIR: join(work, "logs") }, routes: toolRegistration(branchRepo) },

  { name: "handoff with branch options", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1", "--branch", "x"] },
  { name: "handoff missing session", argv: ["push", "--handoff", handoffFiles.valid] },
  { name: "handoff missing file", argv: ["push", "--handoff", join(files, "nope.json"), "--session-id", "sess-1"] },
  { name: "handoff directory", argv: ["push", "--handoff", files, "--session-id", "sess-1"] },
  { name: "handoff too large", argv: ["push", "--handoff", handoffFiles.large, "--session-id", "sess-1"] },
  { name: "handoff invalid utf-8", argv: ["push", "--handoff", handoffFiles.invalidUtf8, "--session-id", "sess-1"] },
  { name: "handoff not json", argv: ["push", "--handoff", handoffFiles.notJson, "--session-id", "sess-1"], known: "json-parse" },
  ...["extraKey", "missingKey", "array", "nullValue", "badId", "dotRepo", "relativeCwd", "blankReason", "longReason", "noUpdates",
    "manyUpdates", "updateKeys", "dotRef", "lockRef", "otherRef", "duplicate", "deleting", "same", "upperSha"]
    .map((key) => ({ name: `handoff invalid ${key}`, argv: ["push", "--handoff", handoffFiles[key], "--session-id", "sess-1"] })),
  { name: "handoff bad session id", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "bad id"] },
  { name: "handoff other digest", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: recorded(row({ digest: "x" })) },
  { name: "handoff recorded", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: recorded(row()) },
  { name: "handoff recorded bom json", argv: ["push", "--handoff", handoffFiles.bom, "--session-id", "sess-1", "--json"], routes: recorded(row({ detail: { phase: "x" } })) },
  { name: "handoff recorded published", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: recorded(row({ status: "published" })) },
  { name: "handoff recorded no document", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: recorded(row({ document: undefined })) },
  { name: "handoff ledger 500", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: { [`GET /v1/push-handoffs/${handoffId}`]: [500, { error: "db" }] } },
  { name: "handoff ledger no token", token: false, argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"] },
  { name: "handoff reconcile missing", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1", "--reconcile"] },
  { name: "handoff reconcile settled", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1", "--reconcile", "--json"], routes: { ...recorded(row({ status: "published", detail: { localSynchronizationRequired: true } })), ...handoffRegistration() } },
  { name: "handoff reconcile rejected", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1", "--reconcile"], routes: { ...recorded(row({ status: "rejected" })), ...handoffRegistration() } },
  { name: "handoff reconcile unknown", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1", "--reconcile"], routes: { ...recorded(row({ status: "unknown" })), ...handoffRegistration() } },
  { name: "handoff not registered", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: { "GET /v1/repositories": ok({ repositories: [] }) } },
  { name: "handoff other repository", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: handoffRegistration({ repository: "LUDIARS/Other" }) },
  { name: "handoff github workflow", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: handoffRegistration({ workflow: "github" }) },
  { name: "handoff scp origin", argv: ["push", "--handoff", handoffFiles.scp, "--session-id", "sess-1"], routes: handoffRegistration({ rootPath: scpHandoffRepo }) },
  { name: "handoff separate object database", argv: ["push", "--handoff", handoffFiles.scp, "--session-id", "sess-1"], routes: handoffRegistration() },
  { name: "handoff wrong tag", argv: ["push", "--handoff", handoffFiles.wrongTag, "--session-id", "sess-1"], routes: handoffRegistration() },
  { name: "handoff tag on branch", argv: ["push", "--handoff", handoffFiles.tagOnBranch, "--session-id", "sess-1"], routes: handoffRegistration() },
  { name: "handoff missing object", argv: ["push", "--handoff", handoffFiles.missingObject, "--session-id", "sess-1"], routes: handoffRegistration() },
  { name: "handoff session 404", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: handoffRegistration() },
  { name: "handoff session 500", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: { ...handoffRegistration(), "GET /v1/sessions/sess-1": [500, { error: "x" }] } },
  { name: "handoff session not json", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: { ...handoffRegistration(), "GET /v1/sessions/sess-1": [200, "<html>"] } },
  { name: "handoff session null", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: { ...handoffRegistration(), "GET /v1/sessions/sess-1": ok(null) } },
  { name: "handoff session other branch", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: { ...handoffRegistration(), ...ccSession({ branch: "feat/x" }) } },
  { name: "handoff session ended", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: { ...handoffRegistration(), ...ccSession({ status: "ended" }) } },
  { name: "handoff not created", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: { ...handoffRegistration(), ...ccSession(), "POST /v1/push-handoffs": ok({ created: false }) } },
  { name: "handoff not approved", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: { ...handoffRegistration(), ...ccSession(), ...ledgerRoutes, "POST /v1/sessions/sess-1/push-check": ok({ allowed: true, reason: "approved" }) } },
  { name: "handoff approval 403", argv: ["push", "--handoff", handoffFiles.tag, "--session-id", "sess-1"], routes: { ...handoffRegistration(), ...ccSession(), ...ledgerRoutes, "POST /v1/sessions/sess-1/push-check": [403, { allowed: false }] } },
  { name: "handoff rejected conflict", argv: ["push", "--handoff", handoffFiles.valid, "--session-id", "sess-1"], routes: { ...handoffRegistration(), ...ccSession(), ...ledgerRoutes, [`POST /v1/push-handoffs/${handoffId}/transition`]: [409, { error: "moved" }] } },
  { name: "handoff approved without app", argv: ["push", "--handoff", handoffFiles.tag, "--session-id", "sess-1"], routes: { ...handoffRegistration(), ...ccSession(), ...ledgerRoutes, ...approved } },
  { name: "handoff approved no base ref", argv: ["push", "--handoff", handoffFiles.dotted, "--session-id", "sess-1"], routes: { ...handoffRegistration(), ...ccSession(), ...ledgerRoutes, ...approved, "GET /v1/repositories": ok({ repositories: [{ repository: "LUDIARS/Sample", rootPath: handoffRepo }] }) } },
);

// ---- run ----------------------------------------------------------------------------------------
const substitute = (argv) => argv.map((value) => value.replaceAll("{files}", files));
const failures = [];
let compared = 0;

function differences(name, left, right) {
  const out = [];
  // The service log lines on stderr carry the clock and the process id.
  const text = (value) => typeof value === "string"
    ? value.replace(/\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z/g, "<ISO time>").replace(/"pid":\d+/g, '"pid":<pid>')
    : value;
  for (const key of ["code", "stdout", "stderr"]) {
    if (text(left[key]) !== text(right[key])) out.push(`${name}: ${key}\n  node:   ${JSON.stringify(left[key])}\n  native: ${JSON.stringify(right[key])}`);
  }
  // The request clocks (checkedAt, the ledger's now and approvedAt) are compared by shape only.
  const stamp = (requests) => JSON.stringify(requests)
    .replace(/\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z/g, "<ISO time>")
    .replace(/(\\"approvedAt\\":)\d+/g, "$1<ms>");
  const a = stamp(left.requests);
  const b = stamp(right.requests);
  if (a !== b) out.push(`${name}: requests\n  node:   ${a}\n  native: ${b}`);
  return out;
}

let caseIndex = 0;
for (const testCase of cases) {
  caseIndex += 1;
  // PARITY_ONLY=<text> runs only the cases whose name contains it (for local iteration).
  if (process.env.PARITY_ONLY && !testCase.name.includes(process.env.PARITY_ONLY)) continue;
  routes = testCase.routes ?? {};
  const argv = substitute(testCase.argv);
  if (!testCase.config) {
    const dir = join(work, `case-${caseIndex}`);
    mkdirSync(dir);
    const env = baseEnv(dir, testCase.env);
    if (testCase.token !== false) config.writeWorkflowToken("parity-token-value", env);
    const result = await both(argv, { env, input: testCase.input });
    // Node probes the services concurrently, so the order its requests reach the API is not fixed.
    if (testCase.sortRequests) {
      for (const side of [result.node, result.native]) side.requests.sort((a, b) => JSON.stringify(a).localeCompare(JSON.stringify(b)));
    }
    if (testCase.known === "json-parse") {
      for (const side of [result.node, result.native]) {
        if (side.code === 1 && side.stderr.startsWith("Error: ")) side.stderr = "Error: <JSON.parse failure>\n";
      }
    }
    // The native CLI alone has the key for Concordia's notices (spec/plan/native-migration.md, known differences).
    if (testCase.name.startsWith("help")) {
      result.native.stdout = result.native.stdout.replace(/^ {2}revisor config (?:concordia-notice-token|service-link) .*\n/gm, "");
    }
    if (process.env.PARITY_SHOW) process.stdout.write(`== ${testCase.name}\n${JSON.stringify(result.node)}\n`);
    compared += 1;
    failures.push(...differences(testCase.name, result.node, result.native));
    continue;
  }
  // Config commands: each side writes its own directory, seeded the same way.
  const sides = {};
  for (const side of ["node", "native"]) {
    const dir = join(work, `case-${caseIndex}-${side}`);
    mkdirSync(dir);
    const env = baseEnv(dir, testCase.env);
    config.writeWorkflowToken("parity-token-value", env);
    config.writeDiscordWebhookUrl("https://discord.com/api/webhooks/9/seed", env);
    config.writeGitHubAppCredentials({ appId: "99", privateKey: "-----BEGIN PRIVATE KEY-----\nseed\n-----END PRIVATE KEY-----\n" }, env);
    sides[side] = { dir, env };
  }
  requests = [];
  const node = await run(process.execPath, ["--no-warnings", "--import", preload, cli, ...argv], { env: sides.node.env, input: testCase.input });
  const native = await run(nativeBin, argv, { env: sides.native.env, input: testCase.input });
  compared += 1;
  const normalize = (result, side) => ({ ...result, stdout: result.stdout.replaceAll(sides[side].dir, "<dir>"), stderr: result.stderr.replaceAll(sides[side].dir, "<dir>"), requests: [] });
  failures.push(...differences(testCase.name, normalize(node, "node"), normalize(native, "native")));
  // Read back across: Node reads what native wrote and the other way round.
  for (const follow of testCase.after ?? []) {
    const nodeReadsNative = await run(process.execPath, ["--no-warnings", "--import", preload, cli, ...follow], { env: sides.native.env });
    const nativeReadsNode = await run(nativeBin, follow, { env: sides.node.env });
    compared += 1;
    failures.push(...differences(`${testCase.name} / ${follow.join(" ")} across`, { ...nodeReadsNative, requests: [] }, { ...nativeReadsNode, requests: [] }));
  }
  // The stored files: same shape, and each decrypts with the other's key handling to the same value.
  const stored = {};
  for (const side of ["node", "native"]) {
    let text = null;
    try { text = readFileSync(sides[side].env.REVISOR_CONFIG_PATH, "utf8"); } catch { /* missing */ }
    stored[side] = text === null ? null : JSON.parse(text);
  }
  const shape = (value) => JSON.stringify(value, (key, inner) =>
    crypto.isEncryptedBlob(inner) ? "<encrypted>" : inner);
  if (shape(stored.node) !== shape(stored.native)) {
    failures.push(`${testCase.name}: stored config\n  node:   ${shape(stored.node)}\n  native: ${shape(stored.native)}`);
  }
  for (const key of testCase.secret ?? []) {
    const read = (side) => {
      const master = readFileSync(sides[side].env.REVISOR_KEY_PATH, "utf8").trim();
      try {
        return crypto.decryptString(stored[side]?.secrets?.[key], master);
      } catch (error) {
        return `throws ${error.message}`;
      }
    };
    compared += 1;
    if (read("node") !== read("native")) failures.push(`${testCase.name}: secret ${key} decrypts differently`);
  }
}

server.close();
rmSync(work, { recursive: true, force: true });
if (failures.length > 0) {
  process.stdout.write(`${failures.join("\n")}\n${failures.length} difference(s) in ${compared} comparison(s).\n`);
  process.exit(1);
}
process.stdout.write(`cli parity: ${compared} comparison(s), no differences.\n`);
