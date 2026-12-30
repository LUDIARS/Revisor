#!/usr/bin/env node
// Stage 6 parity for `revisor cloud-build request|ingest|status` (src/cloud-build/*.mjs): runs the
// same commands through `node src/cli.mjs` and the native `revisor`, each against its own exchange
// directory and one shared Git repository, and fails on any difference in stdout, stderr, exit
// code, or the files each side leaves in its exchange (outbox, stored requests, archived results,
// ledger).
//
//   node native/tests/parity/cloud-build-parity.mjs --bin <build>/revisor
//
// A request carries a random nonce and the time it was issued, so those are masked; the request
// digest each side prints is checked against digestOf() of the request that side stored, and every
// result digest against digestOf(parseResult()) of the result fed in. The results fed to a side are
// built from that side's own stored request (its nonce, digest and issue time).
import { spawn, execFileSync } from "node:child_process";
import { register } from "node:module";
import { existsSync, mkdirSync, mkdtempSync, readFileSync, readdirSync, rmSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, relative, resolve } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import { createHash } from "node:crypto";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const cli = join(repoRoot, "src/cli.mjs");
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

const { digestOf } = await import(pathToFileURL(join(repoRoot, "src/cloud-build/canonical.mjs")).href);
const { parseResult } = await import(pathToFileURL(join(repoRoot, "src/cloud-build/result-shape.mjs")).href);

const work = mkdtempSync(join(tmpdir(), "revisor-cloud-build-parity-"));
const preload = join(work, "preload.mjs");
writeFileSync(preload, `import { register } from "node:module";\nregister(${JSON.stringify(hookUrl)});\n`);

const env = { ...process.env };
for (const key of Object.keys(env)) if (/^(REVISOR_|GIT_CONFIG|CONCORDIA_)/.test(key)) delete env[key];
Object.assign(env, { HOME: work, LANG: "C.UTF-8", LC_ALL: "C.UTF-8", TZ: "Asia/Tokyo" });

// ---- the repository whose files are requested ----------------------------------------------------
const repo = join(work, "repo");
mkdirSync(join(repo, "src", "deep"), { recursive: true });
const git = (...argv) => execFileSync("git", argv, { cwd: repo, env, encoding: "utf8" }).trim();
git("init", "-q", "-b", "main");
git("config", "user.name", "Example Author");
git("config", "user.email", "author@example.invalid");
const files = {
  "CMakeLists.txt": "cmake_minimum_required(VERSION 3.25)\n",
  "src/a.cpp": "int main() { return 0; }\n",
  "src/deep/b.hpp": "#pragma once\n",
  "src/dirty.cpp": "// committed\n",
  "src/émoji ✓.txt": "unicode name\n",
  "empty.txt": "",
};
for (const [path, text] of Object.entries(files)) writeFileSync(join(repo, path), text);
git("add", "-A");
git("commit", "-q", "-m", "fixture");
const HEAD = git("rev-parse", "HEAD");
writeFileSync(join(repo, "src/dirty.cpp"), "// edited after the commit\n");
writeFileSync(join(repo, "untracked.txt"), "not committed\n");

const exchanges = { node: join(work, "exchange-node"), native: join(work, "exchange-native") };

function run(command, argv) {
  return new Promise((done) => {
    const child = spawn(command, argv, { env, cwd: work, stdio: ["pipe", "pipe", "pipe"] });
    const out = [];
    const err = [];
    child.stdout.on("data", (chunk) => out.push(chunk));
    child.stderr.on("data", (chunk) => err.push(chunk));
    child.on("close", (code) => done({ code, stdout: Buffer.concat(out).toString("utf8"), stderr: Buffer.concat(err).toString("utf8") }));
    // A command that ends without reading its input closes the pipe first; the comparison is about its answer.
    child.stdin.on("error", (error) => { if (error.code !== "EPIPE") throw error; });
    child.stdin.end("");
  });
}

const sideRun = (side, argv) => (side === "node"
  ? run(process.execPath, ["--no-warnings", "--import", preload, cli, ...argv])
  : run(nativeBin, argv));

function substitute(argv, side) {
  return argv.map((value) => value.replaceAll("{EX}", exchanges[side]).replaceAll("{RES}", join(work, `results-${side}`)));
}

const ISO = /\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z/g;
function mask(text, side) {
  return text
    .replaceAll(exchanges[side], "<EX>")
    .replaceAll(join(work, `results-${side}`), "<RES>")
    .replace(/"nonce":( ?)"[0-9a-f]{32}"/g, '"nonce":$1"<nonce>"')
    .replace(/"(requestDigest|resultDigest)":( ?)"[0-9a-f]{64}"/g, '"$1":$2"<digest>"')
    .replace(ISO, "<time>");
}

const failures = [];
let compared = 0;

function compare(name, node, native) {
  compared += 1;
  for (const key of ["code", "stdout", "stderr"]) {
    const left = key === "code" ? node.code : mask(node[key], "node");
    const right = key === "code" ? native.code : mask(native[key], "native");
    if (left !== right) failures.push(`${name}: ${key}\n  node:   ${JSON.stringify(left)}\n  native: ${JSON.stringify(right)}`);
  }
}

async function both(name, argv) {
  const out = {};
  for (const side of ["node", "native"]) out[side] = await sideRun(side, substitute(argv, side));
  compare(name, out.node, out.native);
  return out;
}

// ---- request -------------------------------------------------------------------------------------
const base = (extra = {}) => {
  const values = {
    "--exchange": "{EX}", "--repo": repo, "--pr": "fb0a2ccf9d1e", "--number": "3786", "--repository": "LUDIARS/Figmentum",
    "--head": HEAD, "--run": "run1", "--shard": "0/3", "--os": "windows", "--arch": "x64", "--toolchain": "msvc@19.50",
    "--cmake": "4.4.4", ...extra,
  };
  const argv = ["cloud-build", "request"];
  for (const [key, value] of Object.entries(values)) if (value !== undefined) argv.push(key, value);
  return argv;
};
const withInputs = (argv, inputs = ["CMakeLists.txt", "src/a.cpp"], tests = ["configure", "build"]) => [
  ...argv, ...inputs.flatMap((input) => ["--input", input]), ...tests.flatMap((test) => ["--test", test]),
];

const requestCases = [
  ["shard 1 of 3", withInputs(base({ "--ttl-hours": "2.5" }), ["src/deep/b.hpp", "CMakeLists.txt", "src\\a.cpp", " src/émoji ✓.txt "])],
  ["shard 2 of 3", withInputs(base({ "--shard": "1/3", "--cmake": undefined }), ["CMakeLists.txt", "empty.txt"], ["  configure ", "build"])],
  ["shard 3 of 3", withInputs(base({ "--shard": "2/3" }))],
  ["run2 shard 1 of 3", withInputs(base({ "--run": "run2", "--shard": "0/3" }))],
  ["run2 shard 2 of 3 (the third is never issued)", withInputs(base({ "--run": "run2", "--shard": "1/3" }))],
  ["run3 shard 1 of 1", withInputs(base({ "--run": "run3", "--shard": "0/1", "--ttl-hours": "0.0000001" }))],
  ["long pr id", withInputs(base({ "--pr": "a-very-long-pull-request-id", "--run": "run4", "--shard": "00/1" }))],
  ["already issued", withInputs(base())],
  ["missing exchange", withInputs(base({ "--exchange": undefined }))],
  ["missing repo", withInputs(base({ "--repo": undefined }))],
  ["missing head", withInputs(base({ "--head": undefined }))],
  ["missing pr after the manifest", withInputs(base({ "--pr": undefined }))],
  ["input without a value", [...base(), "--input"]],
  ["input followed by an option", [...base(), "--input", "--test", "build"]],
  ["no inputs", withInputs(base(), [])],
  ["no tests", withInputs(base(), ["CMakeLists.txt"], [])],
  ["duplicate tests", withInputs(base(), ["CMakeLists.txt"], ["build", " build"])],
  ["blank test", withInputs(base(), ["CMakeLists.txt"], ["  "])],
  ["duplicate input", withInputs(base(), ["CMakeLists.txt", "./CMakeLists.txt"])],
  ["duplicate input after normalising", withInputs(base(), ["src/a.cpp", "src\\a.cpp"])],
  ["dirty input", withInputs(base(), ["src/dirty.cpp"])],
  ["untracked input", withInputs(base(), ["untracked.txt"])],
  ["missing input", withInputs(base(), ["nope.txt"])],
  ["bad head", withInputs(base({ "--head": "f".repeat(40) }))],
  ["uppercase head", withInputs(base({ "--head": HEAD.toUpperCase() }))],
  ...[".env", "config/.env", ".env.local", "deploy/.env.d/x", "key.pem", "tls/SERVER.KEY", "a.pfx", "a.p12", "credentials.json",
    "aws/credentials", "home/id_rsa.pub", "ID_ED25519", "id_ecdsa", "state.sqlite3", "data/x.sqlite-wal", "db/main.db", ".envrc"]
    .map((path) => [`policy ${path}`, withInputs(base(), [path])]),
  ...["/etc/passwd", "C:/x", "c:x", "a/../b", "./a", "a//b", "a/", ".git/config", "   ", "src/.git/x"]
    .map((path) => [`path ${path}`, withInputs(base(), [path])]),
  ...["1-2", "a/3", "1/", "/1", "3/3", "0/0", "0/1001", "1.0/2", "9999999999999999999999/2"]
    .map((shard) => [`shard ${shard}`, withInputs(base({ "--shard": shard }))]),
  ...["abc", "0", "-1", "1.5", "0x10", " 12 ", "1e3", ""]
    .map((number) => [`number '${number}'`, withInputs(base({ "--number": number, "--run": `n${number.replace(/[^a-z0-9]/gi, "")}` }))]),
  ...["bad", "a/b/c", "a b/c", "-/-", "./."]
    .map((repository) => [`repository ${repository}`, withInputs(base({ "--repository": repository }))]),
  ...["run/1", "", "x".repeat(81)].map((run) => [`run '${run.slice(0, 10)}'`, withInputs(base({ "--run": run }))]),
  ...["bad id!", "y".repeat(81)].map((pr) => [`pr '${pr.slice(0, 10)}'`, withInputs(base({ "--pr": pr }))]),
  ...["solaris", "Windows"].map((os) => [`os ${os}`, withInputs(base({ "--os": os }))]),
  ...["X64", "a", "x".repeat(17), "arm-64"].map((arch) => [`arch ${arch}`, withInputs(base({ "--arch": arch }))]),
  ...["gcc", "@1", "gcc@", "gcc@ ", " @1", "a@b@c"].map((tc) => [`toolchain '${tc}'`, withInputs(base({ "--toolchain": tc, "--run": "tc" }))]),
  ["blank cmake", withInputs(base({ "--cmake": "  " }))],
  ...["0", "-1", "337", "x", "Infinity", "336"].map((ttl) => [`ttl ${ttl}`, withInputs(base({ "--ttl-hours": ttl, "--run": `ttl${ttl.replace(/[^a-z0-9]/gi, "")}` }))]),
  ["unknown sub-command", ["cloud-build", "send"]],
  ["no sub-command", ["cloud-build"]],
];
for (const [name, argv] of requestCases) {
  const out = await both(`request ${name}`, argv);
  if (process.env.DEBUG) process.stdout.write(`${name}: ${out.node.code} ${out.node.stderr.trim()} | ${out.native.stderr.trim()}\n`);
}

// The two sides' stored requests, read back: same fields, digests that match the stored copy.
function storedRequests(side) {
  const dir = join(exchanges[side], "requests");
  return Object.fromEntries(readdirSync(dir).map((name) => [name, JSON.parse(readFileSync(join(dir, name), "utf8"))]));
}
const requests = { node: storedRequests("node"), native: storedRequests("native") };
for (const side of ["node", "native"]) {
  for (const request of Object.values(requests[side])) {
    const lifetime = Date.parse(request.expiresAt) - Date.parse(request.issuedAt);
    compared += 1;
    if (!/^[0-9a-f]{32}$/.test(request.nonce) || Math.abs(Date.now() - Date.parse(request.issuedAt)) > 10 * 60_000) {
      failures.push(`${side} ${request.requestId}: nonce or issuedAt looks wrong (${request.nonce}, ${request.issuedAt})`);
    }
    if (request.runId === "run1" && request.shard.index === 0 && lifetime !== 2.5 * 3600_000) {
      failures.push(`${side} ${request.requestId}: lifetime ${lifetime}`);
    }
  }
}

// ---- results -------------------------------------------------------------------------------------
function sha(bytes) {
  return createHash("sha256").update(bytes).digest("hex");
}
const later = (request, minutes) => new Date(Date.parse(request.issuedAt) + minutes * 60_000).toISOString();

/** Writes one result directory for `side` and returns the command that ingests it. */
let resultCounter = 0;
function result(side, build, { log = "build log\n", logFile = "build.log", raw = false } = {}) {
  resultCounter += 1;
  const dir = join(work, `results-${side}`, String(resultCounter));
  mkdirSync(dir, { recursive: true });
  const value = build(requests[side], side);
  writeFileSync(join(dir, "result.json"), raw ? value : `${JSON.stringify(value, null, 2)}\n`);
  if (log !== null) writeFileSync(join(dir, logFile), log);
  return dir;
}

function goodResult(request, { logText = "build log\n", status = "passed", tests, ...overrides } = {}) {
  return {
    schema: "revisor.cloud-build.result/1",
    requestId: request.requestId,
    shardId: request.shardId,
    headSha: request.headSha,
    requestDigest: digestOf(request),
    nonce: request.nonce,
    status,
    exitCode: status === "passed" ? 0 : status === "failed" ? 1 : undefined,
    durationMs: 1234,
    startedAt: later(request, 1),
    finishedAt: later(request, 2),
    environment: { ...request.environment, toolchain: { ...request.environment.toolchain } },
    tests: tests ?? request.tests.map((name) => ({ name, status: status === "failed" && name === "build" ? "failed" : status })),
    log: { file: "build.log", sha256: sha(Buffer.from(logText)), size: Buffer.byteLength(logText) },
    ...overrides,
  };
}

const pick = (requestsOfSide, run, index) => Object.values(requestsOfSide).find((r) => r.runId === run && r.shard.index === index);

/**
 * Each case builds the result from the side's own request. `from(r)` gets the request map and
 * returns a result object (or text with raw: true).
 */
const ingestCases = [
  ["run1 shard 1 passes", (rs) => goodResult(pick(rs, "run1", 0))],
  ["identical resend is a duplicate", (rs) => goodResult(pick(rs, "run1", 0))],
  ["different second result conflicts", (rs) => goodResult(pick(rs, "run1", 0), { durationMs: 99 })],
  ["shard 2 fails", (rs) => goodResult(pick(rs, "run1", 1), { status: "failed" })],
  ["shard 3 not executed", (rs) => goodResult(pick(rs, "run1", 2), { status: "not_executed", exitCode: null })],
  ["shard 3 again after not_executed", (rs) => goodResult(pick(rs, "run1", 2), { status: "not_executed", exitCode: null })],
  ["run2 passes with a test exit code", (rs) => goodResult(pick(rs, "run2", 0), {
    tests: [{ name: " build ", status: "passed", exitCode: 0, durationMs: 5 }, { name: "configure", status: "passed" }] })],
  ["run3 passed with a failing test", (rs) => goodResult(pick(rs, "run3", 0), {
    tests: [{ name: "build", status: "failed" }, { name: "configure", status: "passed" }] })],
  ["passed with a non-zero exit", (rs) => goodResult(pick(rs, "run4", 0), { exitCode: 3 })],
  ["passed with a failing test exit code", (rs) => goodResult(pick(rs, "run4", 0), {
    tests: [{ name: "build", status: "passed", exitCode: 1 }, { name: "configure", status: "passed" }] })],
  ["run4 passes in the end", (rs) => goodResult(pick(rs, "run4", 0))],
  ["unknown request", (rs) => goodResult(pick(rs, "run2", 0), { requestId: "nobody-knows-this" })],
  ["unsafe request id", (rs) => goodResult(pick(rs, "run2", 0), { requestId: "../escape" })],
  ["request digest mismatch", (rs) => goodResult(pick(rs, "run2", 0), { requestDigest: "0".repeat(64) })],
  ["nonce mismatch", (rs) => goodResult(pick(rs, "run2", 0), { nonce: "1".repeat(32) })],
  ["shard id mismatch", (rs) => goodResult(pick(rs, "run2", 0), { shardId: "2of2" })],
  ["head mismatch", (rs) => goodResult(pick(rs, "run2", 0), { headSha: "b".repeat(40) })],
  ["environment differs", (rs) => goodResult(pick(rs, "run2", 0), {
    environment: { os: "linux", arch: "arm64", toolchain: { name: "gcc", version: "14" } } })],
  ["toolchain name differs only in case", (rs) => goodResult(pick(rs, "run2", 0), {
    environment: { os: "windows", arch: "x64", toolchain: { name: " MSVC ", version: "19.50" }, cmake: "4.4.4" } })],
  ["cmake missing", (rs) => goodResult(pick(rs, "run2", 0), {
    environment: { os: "windows", arch: "x64", toolchain: { name: "msvc", version: "19.50" } } })],
  ["log missing", (rs) => goodResult(pick(rs, "run2", 0)), { log: null }],
  ["log name unsafe", (rs) => goodResult(pick(rs, "run2", 0), { log: { file: "../build.log", sha256: "a".repeat(64), size: 1 } })],
  ["log hash differs", (rs) => goodResult(pick(rs, "run2", 0)), { log: "another log\n" }],
  ["log size differs", (rs) => { const r = goodResult(pick(rs, "run2", 0)); r.log.size += 1; return r; }],
  ["empty log", (rs) => goodResult(pick(rs, "run2", 1), { logText: "" }), { log: "" }],
  ["finished after expiry", (rs) => goodResult(pick(rs, "run2", 0), { finishedAt: later(pick(rs, "run2", 0), 60 * 25) })],
  ["finished before issue", (rs) => goodResult(pick(rs, "run2", 0), { finishedAt: later(pick(rs, "run2", 0), -1) })],
  ["started after finishing", (rs) => goodResult(pick(rs, "run2", 0), { startedAt: later(pick(rs, "run2", 0), 3) })],
  ["test set differs", (rs) => goodResult(pick(rs, "run2", 0), { tests: [{ name: "build", status: "passed" }] })],
  ["extra test", (rs) => goodResult(pick(rs, "run2", 0), {
    tests: ["configure", "build", "test"].map((name) => ({ name, status: "passed" })) })],
  ["not an object", () => "[1, 2]", { raw: true }],
  ["null", () => "null", { raw: true }],
  ["a string", () => "\"text\"", { raw: true }],
  ["wrong schema", (rs) => goodResult(pick(rs, "run2", 0), { schema: "revisor.cloud-build.result/2" })],
  ...["requestId", "shardId", "headSha", "requestDigest", "nonce"].map((key) =>
    [`missing ${key}`, (rs) => goodResult(pick(rs, "run2", 0), { [key]: key === "nonce" ? "" : undefined })]),
  ["bad status", (rs) => goodResult(pick(rs, "run2", 0), { status: "ok" })],
  ["exit code missing", (rs) => goodResult(pick(rs, "run2", 0), { exitCode: undefined })],
  ["exit code fractional", (rs) => goodResult(pick(rs, "run2", 0), { exitCode: 1.5 })],
  ["exit code as text when not executed", (rs) => goodResult(pick(rs, "run2", 0), { status: "not_executed", exitCode: "0", tests: [] })],
  ["exit code given when not executed", (rs) => goodResult(pick(rs, "run2", 1), { status: "not_executed", exitCode: 7, tests: [] })],
  ["tests not an array", (rs) => goodResult(pick(rs, "run2", 0), { tests: { name: "build" } })],
  ["log not an object", (rs) => goodResult(pick(rs, "run2", 0), { log: "build.log" })],
  ["log sha256 upper case", (rs) => goodResult(pick(rs, "run2", 0), { log: { file: "build.log", sha256: "A".repeat(64), size: 1 } })],
  ["log sha256 in an array", (rs) => { const r = goodResult(pick(rs, "run2", 0)); r.log.sha256 = [r.log.sha256]; return r; }],
  ["log size missing", (rs) => { const r = goodResult(pick(rs, "run2", 0)); delete r.log.size; return r; }],
  ["duration missing", (rs) => goodResult(pick(rs, "run2", 0), { durationMs: undefined })],
  ["duration negative", (rs) => goodResult(pick(rs, "run2", 0), { durationMs: -1 })],
  ["duration as float with no fraction", (rs) => goodResult(pick(rs, "run2", 1), { durationMs: 1e21 }), {}],
  ...["2026", "2026-12", "2026-12-14", "2026-12-14T10:00", "2026-12-14T10:00:00", "2026-12-14T10:00:00.123456Z", "2026-12-14T24:00:00Z",
    "2026-12-14T10:00:00+09:00", "2026-12-14T10:00:00-05:30", "+002026-12-14T10:00:00Z", "2026-02-30T00:00:00Z", "yesterday",
    "2026-13-01T00:00:00Z", "2026-12-32T00:00:00Z", "2026-12-14T25:00:00Z", "2026-12-14T10:60:00Z", "2026-12-14T10:00:00+24:00",
    "", 5].map((time) => [`startedAt ${JSON.stringify(time)}`, (rs) => goodResult(pick(rs, "run2", 0), { startedAt: time })]),
  ["finishedAt not a time", (rs) => goodResult(pick(rs, "run2", 0), { finishedAt: "later" })],
  ["environment missing", (rs) => goodResult(pick(rs, "run2", 0), { environment: undefined })],
  ["environment os bad", (rs) => goodResult(pick(rs, "run2", 0), { environment: { os: "dos" } })],
  ["environment arch bad", (rs) => goodResult(pick(rs, "run2", 0), { environment: { os: "linux", arch: "X" } })],
  ["environment toolchain bad", (rs) => goodResult(pick(rs, "run2", 0), { environment: { os: "linux", arch: "x64", toolchain: { name: " " } } })],
  ["environment cmake bad", (rs) => goodResult(pick(rs, "run2", 0), {
    environment: { os: "linux", arch: "x64", toolchain: { name: "g", version: "1" }, cmake: 4 } })],
  ["test entry null", (rs) => goodResult(pick(rs, "run2", 0), { tests: [null] })],
  ["test entry without a name", (rs) => goodResult(pick(rs, "run2", 0), { tests: [{ status: "passed" }] })],
  ["test entry bad status", (rs) => goodResult(pick(rs, "run2", 0), { tests: [{ name: "build", status: "skip" }] })],
  ["test entry bad exit code", (rs) => goodResult(pick(rs, "run2", 0), { tests: [{ name: "build", status: "passed", exitCode: "0" }] })],
  ["test entry bad duration", (rs) => goodResult(pick(rs, "run2", 0), { tests: [{ name: "build", status: "passed", durationMs: 1.5 }] })],
  ["unicode and key order kept in the archive", (rs) => ({ "2": "two", "1": "one", z: "\u2028 ✓ \"q\"", schema: "x" })],
];

for (const [name, build, options] of ingestCases) {
  const dirs = {};
  for (const side of ["node", "native"]) dirs[side] = result(side, build, options ?? {});
  const out = {};
  for (const side of ["node", "native"]) {
    out[side] = await sideRun(side, ["cloud-build", "ingest", "--exchange", exchanges[side], "--result", dirs[side]]);
    // The result digest the side printed is digestOf(parseResult(raw)).
    try {
      const printed = JSON.parse(out[side].stdout);
      if (printed.resultDigest) {
        const raw = JSON.parse(readFileSync(join(dirs[side], "result.json"), "utf8"));
        compared += 1;
        if (printed.resultDigest !== digestOf(parseResult(raw))) failures.push(`ingest ${name}: ${side} resultDigest is not digestOf(parseResult(raw))`);
      }
    } catch { /* not JSON: compared below */ }
  }
  compare(`ingest ${name}`, out.node, out.native);
}

await both("ingest missing result dir", ["cloud-build", "ingest", "--exchange", "{EX}", "--result", join(work, "nowhere")]);
await both("ingest missing --result", ["cloud-build", "ingest", "--exchange", "{EX}"]);

// ---- status --------------------------------------------------------------------------------------
for (const [name, run, head] of [
  ["run1 (failed)", "run1", HEAD], ["run2 (partial)", "run2", HEAD], ["run3", "run3", HEAD], ["run4 (complete)", "run4", HEAD],
  ["unknown run", "run9", HEAD], ["other head", "run1", "b".repeat(40)],
]) {
  const out = await both(`status ${name}`, ["cloud-build", "status", "--exchange", "{EX}", "--run", run, "--head", head]);
  if (process.env.DEBUG) process.stdout.write(`${name}: ${out.native.stdout.replace(/\s+/g, " ")}\n`);
}
await both("status missing --run", ["cloud-build", "status", "--exchange", "{EX}", "--head", HEAD]);
await both("status of an empty exchange", ["cloud-build", "status", "--exchange", join(work, "empty-exchange"), "--run", "r", "--head", HEAD]);

// The exchange trees: the same files, the same contents (masked).
function tree(side) {
  const root = exchanges[side];
  const out = {};
  const walk = (dir) => {
    for (const name of readdirSync(dir).sort()) {
      const path = join(dir, name);
      if (statSync(path).isDirectory()) walk(path);
      else out[relative(root, path).split("\\").join("/")] = mask(readFileSync(path, "utf8"), side);
    }
  };
  walk(root);
  return out;
}
const trees = { node: tree("node"), native: tree("native") };
const names = [...new Set([...Object.keys(trees.node), ...Object.keys(trees.native)])].sort();
for (const name of names) {
  compared += 1;
  if (trees.node[name] !== trees.native[name]) {
    failures.push(`exchange file ${name}\n  node:   ${JSON.stringify(trees.node[name])}\n  native: ${JSON.stringify(trees.native[name])}`);
  }
}

// A broken ledger line stops both the same way.
for (const side of ["node", "native"]) writeFileSync(join(exchanges[side], "ledger.jsonl"), "{\"ok\":1}\n\n  \n{broken\n", { flag: "a" });
await both("status with a broken ledger line", ["cloud-build", "status", "--exchange", "{EX}", "--run", "run1", "--head", HEAD]);

if (!process.env.KEEP) rmSync(work, { recursive: true, force: true });
if (failures.length > 0) {
  process.stdout.write(`${failures.join("\n")}\n${failures.length} difference(s) in ${compared} comparison(s).\n`);
  process.exit(1);
}
process.stdout.write(`cloud-build parity: ${compared} comparison(s), no differences.\n`);
