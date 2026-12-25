#!/usr/bin/env node
// Stage 4f parity for `revisor-native serve`: one state DB, seeded by the Node stores and copied
// twice, is served by src/server.mjs startRevisor and by the C++ server. The same requests go to
// both over real sockets (pages, the /v1 and /api lists, the service versions and PR diffs, a verification write, the notify
// update, a merge that fails on the missing checkout), and a /v1/pr-events WebSocket on each must get the same PR event for the write.
// The session tokens differ by design and compare as a placeholder, as do "now" stamps.
//
//   node native/tests/parity/serve-parity.mjs --bin <build>/revisor-native
import { execFileSync, spawn } from "node:child_process";
import { cpSync, mkdirSync, mkdtempSync, renameSync, rmSync, writeFileSync } from "node:fs";
import { createServer as createHttpServer } from "node:http";
import { connect, createServer } from "node:net";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "./lines.mjs";
import { fileURLToPath, pathToFileURL } from "node:url";
import { randomBytes } from "node:crypto";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_")) delete process.env[name];
}
const { LocalPrStore } = await load("src/state-store.mjs");
const { resolveDbTarget } = await load("src/db-target.mjs");
const { startRevisor } = await load("src/server.mjs");
const { writeWorkflowToken } = await load("src/config.mjs");
const { tryAcquireLock } = await load("src/file-lock.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
const show = process.env.PARITY_SHOW === "1";
const HEAD = "a".repeat(40);
// A made-up token for the temporary config only.
const WORKFLOW_TOKEN = `parity-${randomBytes(9).toString("base64url")}`;
const envFor = (directory) => ({
  REVISOR_CONFIG_PATH: join(directory, "config.json"),
  REVISOR_KEY_PATH: join(directory, "config.key"),
});

/**
 * A workspace both servers run in: an Excubitor catalog, and a checkout with a renamed, an added and a
 * deleted file between two commits, so the version and diff reads reach git, health and the disk.
 */
async function workspace() {
  const root = mkdtempSync(join(tmpdir(), "revisor-serve-workspace-"));
  const alpha = join(root, "Alpha");
  mkdirSync(join(root, "Excubitor", "catalog"), { recursive: true });
  mkdirSync(join(alpha, "src"), { recursive: true });
  const git = (...gitArgs) => execFileSync("git", ["-c", "user.name=parity", "-c", "user.email=parity@localhost", ...gitArgs],
    { cwd: alpha, encoding: "utf8" }).trim();
  git("init", "-q", "-b", "main");
  writeFileSync(join(alpha, "package.json"), `${JSON.stringify({ version: "1.2.3" }, null, 2)}\n`);
  writeFileSync(join(alpha, ".revisor-version"), "1.3.0\n");
  writeFileSync(join(alpha, "src", "old name.txt"), "one\ntwo\nthree\nfour\nfive\n");
  writeFileSync(join(alpha, "src", "gone.txt"), "gone\n");
  git("add", "-A");
  git("commit", "-q", "-m", "first");
  git("tag", "v1.2.0");
  const baseSha = git("rev-parse", "HEAD");
  renameSync(join(alpha, "src", "old name.txt"), join(alpha, "src", "新しい名前.txt"));
  rmSync(join(alpha, "src", "gone.txt"));
  writeFileSync(join(alpha, "src", "added.txt"), "added\n");
  git("add", "-A");
  git("commit", "-q", "-m", "second");
  const headSha = git("rev-parse", "HEAD");

  const health = createHttpServer((incoming, outgoing) => {
    if (incoming.url === "/broken") { outgoing.writeHead(500).end(); return; }
    outgoing.writeHead(200, { "content-type": "application/json" });
    outgoing.end(incoming.url === "/text" ? "not json" : JSON.stringify({ ok: true, version: "1.2.2" }));
  });
  await new Promise((ready) => health.listen(0, "127.0.0.1", ready));
  const { port } = health.address();
  const service = (code, repo, path) => [`  - code: ${code}`, `    name: ${code}`, `    repo: ${repo}`, "    cwd: ${ARS_ROOT}/Alpha",
    ...(path ? ["    health:", "      type: http", `      url: http://localhost:${port}${path}`] : [])];
  writeFileSync(join(root, "Excubitor", "catalog", "services.yaml"), ["services:",
    ...service("alpha", "Example/Alpha", "/ok"), ...service("alpha-worker", "Example/Alpha", "/broken"),
    ...service("beta", "Example/Beta", "/text"), ...service("gamma", "Example/Gamma"), ""].join("\n"));
  return { root, alpha, baseSha, headSha, close: () => new Promise((done) => { health.closeAllConnections(); health.close(done); }) };
}

async function seed(directory, shared) {
  writeWorkflowToken(WORKFLOW_TOKEN, envFor(directory));
  let clock = Date.parse("2026-12-01T00:00:00.000Z");
  let id = 0;
  const store = new LocalPrStore({
    path: join(directory, "revisor.db"),
    database: resolveDbTarget({}),
    legacyPath: join(directory, "revisor.state.json"),
    now: () => new Date(clock += 60_000).toISOString(),
    createId: () => `id-${++id}`,
  });
  await store.registerRepository({ repository: "Example/Tool", rootPath: join(directory, "missing-checkout"), baseRef: "main",
    testCases: [{ name: "unit", command: "npm test" }] });
  const base = { author: "author", headRef: "feat/x", baseRef: "main", baseSha: "b".repeat(40), body: "本文", repository: "Example/Tool" };
  const ids = [];
  ids.push((await store.createPullRequest({ ...base, title: "審査済み", status: "open", checkStatus: "test_ok", headSha: "1".repeat(40), reviewedHeadSha: "1".repeat(40) })).id);
  ids.push((await store.createPullRequest({ ...base, title: "外部検証待ち", status: "open", checkStatus: "running", headSha: HEAD })).id);
  ids.push((await store.createPullRequest({ ...base, title: "マージ済み", status: "merged", checkStatus: "test_ok", headSha: "2".repeat(40), reviewedHeadSha: "2".repeat(40) })).id);
  await store.registerRepository({ repository: "Example/Alpha", rootPath: shared.alpha, baseRef: "main",
    testCases: [{ name: "unit", command: "npm test" }] });
  ids.push((await store.createPullRequest({ ...base, repository: "Example/Alpha", title: "差分のある PR", status: "open", checkStatus: "running",
    baseSha: shared.baseSha, headSha: shared.headSha })).id);
  await store.close();
  return ids;
}

function freePort() {
  return new Promise((resolvePort, reject) => {
    const server = createServer();
    server.once("error", reject);
    server.listen(0, "127.0.0.1", () => {
      const { port } = server.address();
      server.close(() => resolvePort(port));
    });
  });
}

// Both servers wake a review worker, whose startup recovery would rewrite the seeded PRs. The
// comparison is about the server, so a held worker presence lock stands in for a running worker.
async function startNode(directory) {
  const port = await freePort();
  const release = tryAcquireLock(join(directory, "revisor.db.worker"), { label: "worker" });
  const service = await startRevisor({ env: { ...envFor(directory) }, port, cwd: directory, createRetentionSchedule: null });
  return { port, close: async () => { await service.close(); release(); } };
}

async function startNative(directory) {
  const port = await freePort();
  const release = tryAcquireLock(join(directory, "revisor.db.worker"), { label: "worker" });
  const child = spawn(bin, ["serve", "--port", String(port)], {
    cwd: directory,
    env: { PATH: process.env.PATH, HOME: directory, ...envFor(directory) },
    stdio: ["ignore", "pipe", "inherit"],
  });
  const lines = createInterface({ input: child.stdout });
  await new Promise((ready, reject) => {
    child.once("exit", (code) => reject(new Error(`revisor-native serve exited with ${code}`)));
    lines.on("line", (line) => {
      if (show) console.log(`native: ${line}`);
      if (line.startsWith("Revisor: http://127.0.0.1:")) ready();
    });
  });
  return {
    port,
    close: () => new Promise((done) => {
      child.removeAllListeners("exit");
      child.once("exit", () => { release(); done(); });
      child.kill("SIGTERM");
    }),
  };
}

async function request(side, method, path, { body, token, bearer } = {}) {
  const headers = { host: `127.0.0.1:${side.port}` };
  if (token) headers["x-revisor-session"] = token;
  if (bearer) headers.authorization = `Bearer ${WORKFLOW_TOKEN}`;
  if (body !== undefined) headers["content-type"] = "application/json";
  const response = await fetch(`http://127.0.0.1:${side.port}${path}`, {
    method, headers, body: body === undefined ? undefined : JSON.stringify(body),
  });
  const text = await response.text();
  return { status: response.status, type: response.headers.get("content-type"), csp: response.headers.get("content-security-policy"), text };
}

/** A WebSocket on /v1/pr-events that keeps the text frames it gets. */
function openEvents(side, token) {
  return new Promise((opened, reject) => {
    const socket = connect(side.port, "127.0.0.1");
    const messages = [];
    let buffer = Buffer.alloc(0);
    let upgraded = false;
    socket.on("error", reject);
    socket.on("connect", () => {
      socket.write([
        "GET /v1/pr-events HTTP/1.1",
        `Host: 127.0.0.1:${side.port}`,
        `Origin: http://127.0.0.1:${side.port}`,
        "Upgrade: websocket",
        "Connection: Upgrade",
        "Sec-WebSocket-Version: 13",
        `Sec-WebSocket-Key: ${randomBytes(16).toString("base64")}`,
        `Sec-WebSocket-Protocol: revisor-session.${token}`,
        "", "",
      ].join("\r\n"));
    });
    socket.on("data", (chunk) => {
      buffer = Buffer.concat([buffer, chunk]);
      if (!upgraded) {
        const end = buffer.indexOf("\r\n\r\n");
        if (end === -1) return;
        const head = buffer.subarray(0, end).toString("latin1");
        buffer = buffer.subarray(end + 4);
        if (!head.startsWith("HTTP/1.1 101")) {
          reject(new Error(`no upgrade: ${head.split("\r\n")[0]}`));
          return;
        }
        upgraded = true;
        opened({ messages, close: () => socket.destroy() });
      }
      while (buffer.length >= 2) {
        let length = buffer[1] & 0x7f;
        let offset = 2;
        if (length === 126) { if (buffer.length < 4) return; length = buffer.readUInt16BE(2); offset = 4; }
        else if (length === 127) { if (buffer.length < 10) return; length = Number(buffer.readBigUInt64BE(2)); offset = 10; }
        if (buffer.length < offset + length) return;
        if ((buffer[0] & 0x0f) === 1) messages.push(JSON.parse(buffer.subarray(offset, offset + length).toString("utf8")));
        buffer = buffer.subarray(offset + length);
      }
    });
  });
}

const waitFor = async (check, ms = 3000) => {
  const until = Date.now() + ms;
  while (!check() && Date.now() < until) await new Promise((next) => setTimeout(next, 20));
};

const shared = await workspace();
const seedDirectory = mkdtempSync(join(shared.root, "seed-"));
const [reviewed, waiting, , compared] = await seed(seedDirectory, shared);
const nodeDirectory = mkdtempSync(join(shared.root, "node-"));
const nativeDirectory = mkdtempSync(join(shared.root, "native-"));
cpSync(seedDirectory, nodeDirectory, { recursive: true });
cpSync(seedDirectory, nativeDirectory, { recursive: true });
const startedAt = Date.now();
const sides = { node: await startNode(nodeDirectory), native: await startNative(nativeDirectory) };

const tokens = {};
for (const [name, side] of Object.entries(sides)) {
  const page = await request(side, "GET", "/");
  tokens[name] = /const sessionToken = "([^"]+)"/.exec(page.text)?.[1] ?? "";
}

function normalize(name, outcome) {
  const token = tokens[name];
  const port = String(sides[name].port);
  return JSON.stringify(outcome, (_, item) => {
    if (typeof item !== "string") return item;
    let text = token ? item.split(token).join("<token>") : item;
    text = text.split(`127.0.0.1:${port}`).join("127.0.0.1:<port>");
    // V8 quotes the health body it could not parse; the C++ version names only the position.
    text = text.replace(/"Unexpected token (?:[^"\\]|\\.)*"/g, '"<not JSON>"');
    return text.replace(/\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z/g, (stamp) => (Date.parse(stamp) >= startedAt - 1000 ? "<now>" : stamp));
  });
}

const verification = { source: "augur", headSha: HEAD, runId: "run-1", decision: "accept", by: "augur", at: "2026-12-01T00:00:00Z",
  summary: { total: 3, passed: 3, failed: 0, skipped: 0, error: 0 }, bundle: { kind: "unit", testIds: ["t1", "t2", "t3"] }, reportUrl: null, note: null };
const steps = [
  ["page /", "GET", "/"],
  ["page /dashboard", "GET", "/dashboard"],
  ["health", "GET", "/health"],
  ["api lists", "GET", "/api/local-prs", { session: true }],
  ["api repositories", "GET", "/api/repositories", { session: true }],
  ["api jobs", "GET", "/api/jobs", { session: true }],
  ["api without session", "GET", "/api/local-prs"],
  ["v1 lists", "GET", "/v1/local-prs"],
  ["v1 without the token", "GET", "/v1/local-prs", { noBearer: true }],
  ["v1 repositories", "GET", "/v1/repositories"],
  ["v1 detail", "GET", `/v1/local-prs/${reviewed}`],
  ["verification", "POST", `/api/local-prs/${waiting}/verification`, { session: true, body: verification }],
  ["v1 detail after", "GET", `/v1/local-prs/${waiting}`],
  ["notify", "PATCH", "/v1/repositories/Example%2FTool/notify", { body: { notify: { merged: ["concordia"] } } }],
  ["api lists after", "GET", "/api/local-prs", { session: true }],
  // The versions of named services: the catalog, health, package.json and the release state.
  ["service versions", "GET", "/v1/service-versions?service=alpha&service=Example%2FAlpha,gamma&service=beta&service=nobody"],
  ["service versions unnamed", "GET", "/v1/service-versions"],
  ["service versions blank", "GET", "/v1/service-versions?service=%20,"],
  // The comparison of a submitted PR, and the refusals.
  ["pr files", "GET", `/api/local-prs/${compared}/files`, { session: true }],
  ["pr files again", "GET", `/api/local-prs/${compared}/files`, { session: true }],
  ["pr diff renamed", "GET", `/api/local-prs/${compared}/diff?path=${encodeURIComponent("src/新しい名前.txt")}`, { session: true }],
  ["pr diff deleted", "GET", `/api/local-prs/${compared}/diff?path=src%2Fgone.txt`, { session: true }],
  ["pr diff outside", "GET", `/api/local-prs/${compared}/diff?path=package.json`, { session: true }],
  ["pr diff without path", "GET", `/api/local-prs/${compared}/diff`, { session: true }],
  ["pr files unknown", "GET", "/api/local-prs/none/files", { session: true }],
  ["pr files missing checkout", "GET", `/api/local-prs/${waiting}/files`, { session: true }],
  // Stage 5e: the merge runs on both servers; the seeded checkout is missing, so both fail the same way.
  ["merge", "POST", `/v1/local-prs/${reviewed}/merge`, { body: {} }],
  // No merge repository has been prepared yet, so nothing is pending.
  ["publish pending", "POST", "/v1/publish-pending", { body: {} }],
  ["publish pending named", "POST", "/v1/publish-pending", { body: { repository: "Example/Tool" } }],
  // The release API: the seeded checkout is missing, so each reaches git and fails the same way.
  ["release projects", "GET", "/api/releases", { session: true }],
  ["release state", "GET", "/v1/repositories/Example%2FTool/release-state"],
  ["release state unknown", "GET", "/v1/repositories/Example%2FNone/release-state"],
  ["changes", "GET", "/v1/repositories/Example%2FTool/changes?from=v1.0.0"],
  ["release refused", "POST", "/v1/repositories/Example%2FTool/releases", { body: { confirm: true, kind: "minor", expectedVersion: "1.0.0", title: "t", notes: "n" } }],
  ["release unconfirmed", "POST", "/v1/repositories/Example%2FTool/releases", { body: { kind: "minor", expectedVersion: "1.0.0", title: "t", notes: "n" } }],
  ["release invalid", "POST", "/v1/repositories/Example%2FTool/releases", { body: { confirm: true, kind: "patch" } }],
  ["release initialize", "POST", "/api/releases/Example%2FTool/initialize", { session: true, body: { confirmed: true, version: "0.1.0" } }],
  ["release initialize unknown", "POST", "/api/releases/Example%2FNone/initialize", { session: true, body: { confirmed: true, version: "0.1.0" } }],
  ["release publish", "POST", "/api/releases/Example%2FTool/publish", { session: true, body: { confirm: true, kind: "major", expectedVersion: "0.1.0", title: "t", notes: "n", githubRelease: false } }],
  ["release publish unknown", "POST", "/api/releases/Example%2FNone/publish", { session: true, body: { confirm: true, kind: "major", expectedVersion: "0.1.0", title: "t", notes: "n" } }],
  // Stage 6: the quiz routes. None of these starts a generation (that would run the auxiliary model).
  ["quiz list", "GET", "/api/quizzes", { session: true }],
  ["quiz list v1", "GET", "/v1/quizzes?kind=daily&limit=5"],
  ["quiz list bad kind", "GET", "/v1/quizzes?kind=weekly"],
  ["quiz list bad limit", "GET", "/v1/quizzes?limit=-1"],
  ["quiz missing", "GET", "/api/quizzes/daily-2026-12-10", { session: true }],
  ["quiz daily bad date", "POST", "/v1/quizzes/daily", { body: { date: "2026-02-30" } }],
  ["quiz daily unregistered", "POST", "/v1/quizzes/daily", { body: { date: "2026-12-10", repository: "Example/None" } }],
  ["quiz sweep", "POST", "/v1/quizzes/sweep", { body: {} }],
  ["quiz retry missing", "POST", "/v1/quizzes/daily-2026-12-10/retry", { body: {} }],
  ["quiz attempt missing", "POST", "/api/quizzes/daily-2026-12-10/attempts", { session: true, body: { respondent: "dev", answers: [] } }],
];

let failures = 0;
const sockets = {};
for (const [name, side] of Object.entries(sides)) sockets[name] = await openEvents(side, tokens[name]);
for (const [label, method, path, options = {}] of steps) {
  const outcomes = {};
  for (const [name, side] of Object.entries(sides)) {
    const result = await request(side, method, path, { body: options.body, token: options.session ? tokens[name] : undefined, bearer: path.startsWith("/v1/") && !options.noBearer });
    outcomes[name] = normalize(name, result);
  }
  if (outcomes.node !== outcomes.native) {
    failures += 1;
    console.log(`DIFF ${label}\n  node:   ${outcomes.node.slice(0, 1500)}\n  native: ${outcomes.native.slice(0, 1500)}`);
  } else if (show) {
    console.log(`ok ${label} ${outcomes.node.slice(0, 160)}`);
  }
}
// The native server alone answers /api/health (AIFormat RULE_SRE.md §2): no session, these fields only.
{
  const answer = await request(sides.native, "GET", "/api/health");
  const named = await request(sides.native, "GET", "/health");
  const body = JSON.parse(answer.text);
  if (answer.status !== 200 || Object.keys(body).join() !== "ok,service,version" || body.ok !== true
    || body.service !== "revisor" || !body.version || body.version !== JSON.parse(named.text).version) {
    failures += 1;
    console.log(`DIFF api health\n  native: ${JSON.stringify(answer)}`);
  } else if (show) {
    console.log(`ok api health ${answer.text}`);
  }
}
await waitFor(() => sockets.node.messages.length >= 1 && sockets.native.messages.length >= 1);
await new Promise((settle) => setTimeout(settle, 300)); // and nothing more than Node sends
const events = Object.fromEntries(Object.entries(sockets).map(([name, socket]) => [name, normalize(name, socket.messages)]));
if (sockets.node.messages.length === 0 || events.node !== events.native) {
  failures += 1;
  console.log(`DIFF pr-events\n  node:   ${events.node.slice(0, 1500)}\n  native: ${events.native.slice(0, 1500)}`);
} else if (show) {
  console.log(`ok pr-events ${events.node.slice(0, 300)}`);
}
for (const socket of Object.values(sockets)) socket.close();
await sides.node.close();
await sides.native.close();
await shared.close();
rmSync(shared.root, { recursive: true, force: true });
const total = steps.length + 2;
console.log(`serve parity: ${total - failures}/${total} checks agree`);
process.exit(failures ? 1 : 0);
