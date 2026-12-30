#!/usr/bin/env node
// Stage 5b parity for the registered-check sequence: builds one fixture (Git checkouts with fixed
// commit dates, fake executables on PATH, a fake Augur folder and a fake Anatomia folder), copies it
// twice, then makes the same calls on src/ci.mjs, src/praesidium-ci.mjs, src/cpp-code-check-ci.mjs,
// src/native-deps/run.mjs and the modules behind them (one copy) and on `revisor-native checks` (the
// other), and compares values, the onCheckStarted / onCheckResult calls and the submodule-retry waits.
// Each side's root path compares as <root> and every durationMs as <ms>.
//
//   node native/tests/parity/checks-parity.mjs --bin <build>/revisor-native
import { spawn, spawnSync } from "node:child_process";
import { chmodSync, cpSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "./lines.mjs";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_") || name.startsWith("GIT_") || name.startsWith("TEST_")) delete process.env[name];
}
const work = mkdtempSync(join(tmpdir(), "revisor-checks-parity-"));
Object.assign(process.env, {
  HOME: join(work, "home"),
  GIT_CONFIG_NOSYSTEM: "1",
  GIT_AUTHOR_NAME: "Example Author",
  GIT_AUTHOR_EMAIL: "author@example.invalid",
  GIT_COMMITTER_NAME: "Example Author",
  GIT_COMMITTER_EMAIL: "author@example.invalid",
  GIT_AUTHOR_DATE: "2026-12-01T00:00:00Z",
  GIT_COMMITTER_DATE: "2026-12-01T00:00:00Z",
  // The C++ side loads src/praesidium/cli.mjs and the dependency bridge from this checkout.
  REVISOR_NODE_ROOT: repoRoot,
  REVISOR_NODE: process.execPath,
});
// A local run supplies missing packages with --import; the Node children the C++ side starts need it too.
const imports = process.execArgv.flatMap((arg, i, all) => (arg === "--import" ? [all[i + 1]] : arg.startsWith("--import=") ? [arg.slice(9)] : []));
if (imports.length > 0) {
  process.env.NODE_OPTIONS = imports.map((spec) => `--import=${pathToFileURL(resolve(spec)).href}`).join(" ");
}
mkdirSync(process.env.HOME, { recursive: true });

const ci = await load("src/ci.mjs");
const praesidiumCi = await load("src/praesidium-ci.mjs");
const cppCi = await load("src/cpp-code-check-ci.mjs");
const cppRun = await load("src/cpp-code-checks/run.mjs");
const changedLines = await load("src/cpp-code-checks/changed-lines.mjs");
const nativeDeps = await load("src/native-deps/run.mjs");
const setup = await load("src/setup-test-cases.mjs");
const submodule = await load("src/submodule-retry.mjs");
const testEnvironment = await load("src/test-environment.mjs");
const testOutput = await load("src/test-output.mjs");
const evidence = await load("src/augur-evidence.mjs");
const buses = await load("src/augur-test-buses.mjs");
const credentials = await load("src/db-credentials.mjs");
const boundary = await load("src/db-access-boundary.mjs");
const praesidiumFiles = await load("src/praesidium/files.mjs");
const anatomia = await load("src/anatomia.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
const show = process.env.PARITY_SHOW === "1";

function sh(cwd, ...gitArgs) {
  const result = spawnSync("git", gitArgs, { cwd, encoding: "utf8" });
  if (result.status !== 0) throw new Error(`fixture git ${gitArgs.join(" ")}: ${result.stderr}`);
  return result.stdout.trim();
}
function write(path, text) {
  mkdirSync(dirname(path), { recursive: true });
  writeFileSync(path, text);
}
function commit(cwd, message, files) {
  for (const [path, text] of Object.entries(files)) write(join(cwd, path), text);
  sh(cwd, "add", "--all");
  sh(cwd, "commit", "-q", "-m", message);
  return sh(cwd, "rev-parse", "HEAD");
}
function tool(dir, name, body) {
  write(join(dir, name), `#!/bin/sh\n${body}\n`);
  chmodSync(join(dir, name), 0o755);
}

// ---- the fixture ----

const fixture = join(work, "fixture");
const binDir = join(fixture, "bin");
// A token-shaped line is built here so no such text sits in the repository.
const fakeToken = ["gh", "p_", "A".repeat(36)].join("");
tool(binDir, "pass-tool", 'printf "pass:%s\\n" "$*"');
tool(binDir, "fail-tool", `printf "line one\\nGITHUB_TOKEN=${fakeToken}\\n"; printf "failure detail\\n" >&2; exit 4`);
tool(binDir, "env-tool", 'for name in NODE_ENV npm_config_omit npm_config_production REVISOR_DB_ROLE REVISOR_KVS TEST_DATABASE_URL TEST_KVS_URL REVISOR_DATABASE_URL KEEP_ME; do eval "printf \\"%s=%s\\\\n\\" $name \\"\\${$name-unset}\\""; done; exit 1');
tool(binDir, "big-tool", 'i=0; while [ $i -lt 700 ]; do printf "row %04d — détail\\n" $i; i=$((i+1)); done; exit 2');
tool(binDir, "silent-fail", "exit 7");
tool(binDir, "pwd-tool", 'pwd; exit 1');
// A git that fails `submodule update` twice with the Windows resolver message, then succeeds.
const fakeGit = join(fixture, "fakegit");
tool(fakeGit, "git", 'count_file="$HOME/fakegit-count"; n=$(cat "$count_file" 2>/dev/null || echo 0); n=$((n+1)); echo $n > "$count_file"; if [ $n -le 2 ]; then echo "fatal: getaddrinfo() thread failed to start" >&2; exit 128; fi; echo updated');

const augurDir = join(fixture, "augur");
write(join(augurDir, "bin", "augur.mjs"), `
const args = process.argv.slice(2);
const bundle = args[args.indexOf("--bundle") + 1];
const bus = args.includes("--bus") ? args[args.indexOf("--bus") + 1] : null;
const out = (value) => process.stdout.write(typeof value === "string" ? value : JSON.stringify(value));
const db = process.env.TEST_DATABASE_URL ? "db-url" : "no-db-url";
if (bundle === "domain:alpha") out({ runId: "run-alpha", summary: { total: 2, passed: 2, failed: 0 }, status: "passed", durationMs: 1234 });
else if (bundle === "domain:beta") { out({ runId: "run-beta", summary: { total: 3, passed: 1, failed: 2 }, status: "failed" }); process.stderr.write("beta failed\\n"); process.exitCode = 1; }
else if (bundle === "domain:gamma") process.exitCode = 3;
else if (bundle === "domain:delta") out('{"empty":true}\\n');
else if (bundle === "domain:epsilon") { out("garbage"); process.stderr.write("cannot start\\n"); process.exitCode = 1; }
else if (bundle === "domain:zeta") out({ runId: 7, summary: "x", status: "weird" });
else if (bundle === "domain:slow") { out("starting\\n"); setTimeout(() => {}, 5000); }
else if (bundle.startsWith("ids:")) { out({ runId: "run-" + (bus ?? "default"), summary: { total: 1, passed: bus === "db" ? 0 : 1, failed: bus === "db" ? 1 : 0 }, status: bus === "db" ? "failed" : "passed" }); process.stderr.write(bundle + " " + db + "\\n"); if (bus === "db") process.exitCode = 1; }
else { process.stderr.write("unknown bundle " + bundle + "\\n"); process.exitCode = 2; }
`);

const anatomiaDir = join(fixture, "anatomia");
write(join(anatomiaDir, "bin", "anatomia.mjs"), `
let input = "";
process.stdin.on("data", (chunk) => { input += chunk; });
process.stdin.on("end", () => {
  const mode = process.env.FAKE_ANATOMIA ?? "ok";
  if (mode === "crash") { process.stderr.write("boom\\n"); process.exitCode = 1; return; }
  if (mode === "invalid") { process.stdout.write(JSON.stringify({ version: 2, findings: [] })); return; }
  if (mode === "text") { process.stdout.write("not json"); return; }
  const files = input.split("\\n").filter(Boolean);
  const findings = [
    { file: "legacy.cpp", line: 3, rule: "cpp.raw-delete", severity: "error", message: "raw delete" },
    { file: "legacy.cpp", line: 1, rule: "cpp.raw-delete", severity: "error", message: "old delete" },
    { file: "src/feature.cpp", line: 2, rule: "cpp.c-cast", severity: "warning" },
    { file: "src/untracked.hpp", line: 1, rule: "cpp.macro", severity: "info", message: 42 },
    { file: "src/feature.cpp", line: 4, rule: "cpp.naming", severity: "warning", message: "名前" },
  ];
  if (mode === "clean") findings.splice(0, 1);
  process.stdout.write(JSON.stringify({ version: 1, findings, parseErrors: [{ file: "x" }], files }));
});
`);

// proj: a checkout whose PR branch changes C++ and adds an unresolved CMake dependency.
const proj = join(fixture, "proj");
mkdirSync(proj, { recursive: true });
sh(proj, "init", "-q", "-b", "main");
commit(proj, "initial", {
  "README.md": "# Example\n",
  "src/app.js": "export const a = 1;\n",
  "legacy.cpp": "int legacy() {\n  return 1;\n}\n",
  "CMakeLists.txt": "cmake_minimum_required(VERSION 3.20)\nproject(example CXX)\n",
  "sub/keep.txt": "x\n",
});
const projBase = sh(proj, "rev-parse", "HEAD");
sh(proj, "checkout", "-q", "-b", "pr");
commit(proj, "feat: cpp", {
  "legacy.cpp": "int legacy() {\n  return 1;\n  // changed\n}\n",
  "src/feature.cpp": "int feature() {\n  int a = 1;\n  int b = 2;\n  return a + b;\n}\n",
  "CMakeLists.txt": "cmake_minimum_required(VERSION 3.20)\nproject(example CXX)\ninclude(FetchContent)\nFetchContent_Declare(fmt GIT_REPOSITORY https://github.com/fmtlib/fmt.git GIT_TAG ${FMT_TAG})\n",
});
write(join(proj, "src/untracked.hpp"), "#pragma once\n");

// plain: no C++ at all.
const plain = join(fixture, "plain");
mkdirSync(plain, { recursive: true });
sh(plain, "init", "-q", "-b", "main");
commit(plain, "initial", { "README.md": "# Plain\n", "src/app.js": "export const a = 1;\n" });
const plainBase = sh(plain, "rev-parse", "HEAD");
commit(plain, "docs", { "docs/a.md": "a\n" });

// unsafe: a JavaScript change Praesidium blocks.
const unsafe = join(fixture, "unsafe");
mkdirSync(unsafe, { recursive: true });
sh(unsafe, "init", "-q", "-b", "main");
commit(unsafe, "initial", { "README.md": "# Unsafe\n" });
const unsafeBase = sh(unsafe, "rev-parse", "HEAD");
commit(unsafe, "feat: run input", { "src/run.js": "export function run(input) {\n  return eval(input);\n}\n" });

// ledger: an Augur ledger with bus-tagged tests and stored runs.
const ledger = join(fixture, "ledger");
mkdirSync(ledger, { recursive: true });
sh(ledger, "init", "-q", "-b", "main");
const ledgerRecords = [
  { id: "t-b", status: "active", domains: { business: ["busy"] }, tags: ["bus:db"] },
  { id: "t-a", status: "probation", domains: { program: ["busy"] }, tags: ["bus:db"] },
  { id: "t-c", status: "active", domains: { business: ["busy"] }, tags: ["bus:Plain-2"] },
  { id: "t-d", status: "active", domains: { business: ["busy"] } },
  { id: "t-e", status: "retired", domains: { business: ["busy"] }, tags: ["bus:gone"] },
  { id: "t-f", status: "active", domains: { business: ["alpha"] }, tags: ["fast", "bus:x/y"] },
  { id: "t-g", status: "active", domains: { business: ["Busy"] }, tags: ["bus:other"] },
  { id: "t-h", status: "active", domains: { business: "letters" }, tags: ["bus:e"] },
];
commit(ledger, "initial", {
  "README.md": "# Ledger\n",
  ".augur/tests.jsonl": `${ledgerRecords.map((record) => JSON.stringify(record)).join("\n")}\nnot json\n\n`,
  ".augur/tests.config.json": JSON.stringify({ buses: { db: { env: ["TEST_DATABASE_URL"] }, "Plain-2": { env: ["PATH"] } } }),
  ".augur/runs.jsonl": [
    JSON.stringify({ runId: "run-alpha", headSha: "HEADSHA", evidence: ["a", "b"] }),
    JSON.stringify([{ runId: "run-db", headSha: "HEADSHA", evidence: ["c"] }, { runId: "run-x", headSha: "OTHER", evidence: ["d"] }]),
    "broken",
  ].join("\r\n"),
});

const sides = { node: join(work, "node"), native: join(work, "native") };
for (const root of Object.values(sides)) cpSync(fixture, root, { recursive: true });

// ---- the two sides ----

class NativeSide {
  constructor() {
    this.child = spawn(bin, ["checks"], { stdio: ["pipe", "pipe", "inherit"] });
    this.lines = createInterface({ input: this.child.stdout })[Symbol.asyncIterator]();
  }
  async call(name, callArgs) {
    this.child.stdin.write(`${JSON.stringify({ call: name, args: callArgs })}\n`);
    const { value, done } = await this.lines.next();
    if (done) throw new Error("revisor-native checks exited");
    return JSON.parse(value);
  }
  close() { this.child.stdin.end(); }
}

function withEvents(options, events) {
  return {
    ...options,
    wait: async (ms) => { events.push({ wait: ms }); },
    onCheckStarted: async (started) => { events.push({ started }); },
    onCheckResult: async (result) => { events.push({ result }); },
  };
}

const nodeCalls = {
  runSecurePlannedTests: (events, options) => praesidiumCi.runSecurePlannedTests(withEvents(options, events)),
  runCppCheckedTests: (events, options) => cppCi.runCppCheckedTests(withEvents(options, events)),
  runCppCodeChecks: (events, options) => cppRun.runCppCodeChecks(withEvents(options, events)),
  runNativeDependencyCheck: (events, options) => nativeDeps.runNativeDependencyCheck(withEvents(options, events)),
  runPlannedTests: (events, options) => ci.runPlannedTests(withEvents(options, events)),
  runRegisteredTests: (events, options) => ci.runRegisteredTests(withEvents(options, events)),
  captureFailedTestOutput: (_events, result) => testOutput.captureFailedTestOutput(result),
  setupTestCases: (_events, cases) => setup.setupTestCases(cases),
  experienceEvidenceFor: (_events, options) => evidence.experienceEvidenceFor(options),
  augurBusPlanner: (_events, path, domains) => {
    const planFor = buses.augurBusPlanner(path);
    return Object.fromEntries(domains.map((domain) => [domain, planFor(domain)]));
  },
  submoduleRetryDelay: (_events, invocation, result, attempt, platform) =>
    submodule.submoduleRetryDelay(invocation, result, attempt, platform),
  testsPassed: (_events, results) => ci.testsPassed(results),
  parseWrittenLines: (_events, text) => Object.fromEntries(changedLines.parseWrittenLines(text)),
  changedSourcePaths: (_events, root, base) => praesidiumFiles.changedSourcePaths(root, base),
  resolveAnatomiaCli: (_events, folder) => anatomia.resolveAnatomiaCli(folder),
  configuredProcess: (_events, test, cwd, env, platform) => {
    const { env: _env, ...rest } = ci.configuredProcess(test, cwd, env, platform);
    return rest;
  },
  augurOutcome: (_events, domain, result, durationMs, timeoutMs) => ci.augurOutcome(domain, result, durationMs, timeoutMs),
  registeredTestEnvironment: (_events, env) => testEnvironment.registeredTestEnvironment(env),
  withoutDbAccess: (_events, env) => boundary.withoutDbAccess(env),
  withoutDbCredentials: (_events, env) => credentials.withoutDbCredentials(env),
  testDatabaseEnvironment: (_events, env) => credentials.testDatabaseEnvironment(env),
};

async function nodeCall(name, callArgs) {
  const events = [];
  try {
    const value = await nodeCalls[name](events, ...callArgs);
    return { value: value === undefined ? null : JSON.parse(JSON.stringify(value)), events: JSON.parse(JSON.stringify(events)) };
  } catch (error) {
    return { error: { name: "Error", message: error?.message ?? String(error) }, events: JSON.parse(JSON.stringify(events)) };
  }
}

// ---- steps ----

const ROOT = "$root";
const fill = (value, root) => JSON.parse(JSON.stringify(value).replaceAll(ROOT, root));
function maskDurations(value) {
  if (Array.isArray(value)) return value.map(maskDurations);
  if (value && typeof value === "object") {
    return Object.fromEntries(Object.entries(value).map(([key, item]) =>
      [key, key === "durationMs" && typeof item === "number" ? "<ms>" : maskDurations(item)]));
  }
  return value;
}
const mask = (value, root) => maskDurations(JSON.parse(JSON.stringify(value).replaceAll(root, "<root>")));

const basePath = `${ROOT}/bin:${dirname(process.execPath)}:${process.env.PATH}`;
const baseEnv = {
  PATH: basePath,
  HOME: `${ROOT}/home`,
  LANG: "C",
  GIT_CONFIG_NOSYSTEM: "1",
  KEEP_ME: "kept",
};
const productionEnv = {
  ...baseEnv,
  NODE_ENV: "Production ",
  npm_config_omit: "optional,dev",
  REVISOR_DB_ROLE: "worker",
  REVISOR_KVS: "1",
  REVISOR_DATABASE_URL: "postgres://prod.invalid/db",
  TEST_DATABASE_URL: "postgres://test.invalid/db",
  TEST_KVS_URL: " ",
  PGPASSWORD: "x",
};
const tests = {
  pass: { name: "unit", command: "pass-tool", args: ["a", "b c"], cwd: ".", timeoutMs: 60_000 },
  fail: { name: "lint", command: "fail-tool", args: [], cwd: ".", timeoutMs: 60_000 },
  envDb: { name: "db-suite", command: "env-tool", args: [], cwd: ".", timeoutMs: 60_000, database: true },
  envPlain: { name: "env-suite", command: "env-tool", args: [], cwd: "sub", timeoutMs: 60_000 },
  big: { name: "big", command: "big-tool", args: [], cwd: ".", timeoutMs: 60_000 },
  silent: { name: "silent", command: "silent-fail", args: [], cwd: ".", timeoutMs: 60_000 },
  missing: { name: "missing", command: "no-such-tool-xyz", args: [], cwd: ".", timeoutMs: 60_000 },
  pwd: { name: "where", command: "pwd-tool", args: [], cwd: "sub/../sub", timeoutMs: 60_000 },
  escape: { name: "escape", command: "pass-tool", args: [], cwd: "..", timeoutMs: 60_000 },
  installOk: { name: "install", command: "pass-tool", args: ["install"], cwd: ".", timeoutMs: 60_000 },
  setupFail: { name: "Setup-DB", command: "fail-tool", args: [], cwd: ".", timeoutMs: 60_000 },
};
const plan = {
  testSelection: {
    selected: ["unit", "lint"],
    skipped: [{ name: "env-suite", reason: "変更種別 docs を担当しないテストケースです" }],
  },
};
const codeOptions = (extra = {}) => ({
  worktreePath: `${ROOT}/proj`, mergeBase: projBase, anatomiaFolder: `${ROOT}/anatomia`,
  env: { ...baseEnv, ...extra },
});
const longText = `${"x".repeat(100)}\n${"é".repeat(7000)}\nlast line\n`;

const steps = [
  ["captureFailedTestOutput", [{ stdout: "", stderr: "" }]],
  ["captureFailedTestOutput", [{ stdout: " \n\t", stderr: "\u3000" }]],
  ["captureFailedTestOutput", [{ stdout: "out  \n\n", stderr: "err\n" }]],
  ["captureFailedTestOutput", [{ stdout: `token: ${fakeToken}\nnext\n` }]],
  ["captureFailedTestOutput", [{ stdout: longText }]],
  ["captureFailedTestOutput", [{ stdout: "é".repeat(8000) }]],
  ["setupTestCases", [[{ name: " install " }, { name: "setup" }, { name: "setup-db" }, { name: "SETUP-" }, { name: "npm-install" },
    { name: "-install" }, { name: "Bootstrap" }, { name: "restore" }, { name: "configure" }, { name: "submodules" },
    { name: "tests" }, { name: 3 }, {}, { name: "install-all" }, { name: "reinstall" }]]],
  ["setupTestCases", ["nope"]],
  ["submoduleRetryDelay", [{ command: "git", args: ["submodule", "update"] }, { ok: false, exitCode: 128, stderr: "x getaddrinfo() thread failed to start" }, 1, "win32"]],
  ["submoduleRetryDelay", [{ command: "C:\\Git\\git.EXE", args: ["submodule", "update", "--init"] }, { ok: false, exitCode: 1, stderr: "getaddrinfo() thread failed to start" }, 2, "win32"]],
  ["submoduleRetryDelay", [{ command: "git", args: ["submodule", "update"] }, { ok: false, exitCode: 1, stderr: "getaddrinfo() thread failed to start" }, 3, "win32"]],
  ["submoduleRetryDelay", [{ command: "git", args: ["submodule", "update"] }, { ok: false, exitCode: 1, stderr: "getaddrinfo() thread failed to start" }, 1, "linux"]],
  ["submoduleRetryDelay", [{ command: "git", args: ["submodule", "update"] }, { ok: false, exitCode: null, stderr: "getaddrinfo() thread failed to start" }, 1, "win32"]],
  ["submoduleRetryDelay", [{ command: "git", args: ["fetch"] }, { ok: false, exitCode: 1, stderr: "getaddrinfo() thread failed to start" }, 1, "win32"]],
  ["testsPassed", [[]]],
  ["testsPassed", [[{ status: "passed" }, { status: "skipped" }]]],
  ["testsPassed", [[{ status: "passed" }, { status: "error" }]]],
  ["testsPassed", [null]],
  ["parseWrittenLines", ["diff --git a/a.cpp b/a.cpp\n--- a/a.cpp\n+++ b/a.cpp\n@@ -1 +1 @@\n-x\n+y\n@@ -5,0 +6,3 @@\n+a\n@@ -9,2 +11,0 @@\n+++ b/b.h\r\n@@ -0,0 +1,2 @@ int f()\n@@ -1 +3,1 @@\n+++ b/a.cpp\n@@ -20 +30,2 @@\n@@ bogus\n"]],
  ["parseWrittenLines", ["@@ -1 +1 @@\n"]],
  ["configuredProcess", [tests.pass, "/work", { PATH: "/bin" }, "linux"]],
  ["configuredProcess", [tests.pass, "C:\\work", { PATH: "/bin", ComSpec: "C:\\cmd.exe" }, "win32"]],
  ["configuredProcess", [{ ...tests.pass, command: "git" }, "C:\\work", { ComSpec: "C:\\cmd.exe" }, "win32"]],
  ["augurOutcome", ["alpha", { ok: false, timedOut: true, stdout: "partial", stderr: "", exitCode: null }, 5, 1_800_000]],
  ["augurOutcome", ["alpha", { ok: false, timedOut: true, stdout: "", stderr: "", exitCode: null }, 5, 90_000]],
  ["augurOutcome", ["alpha", { ok: false, timedOut: true, stdout: "", stderr: "", exitCode: null }, 5, 1]],
  ["augurOutcome", ["alpha", { ok: false, timedOut: true, stdout: "", stderr: "", exitCode: null }, 5, 100_000_000]],
  ["augurOutcome", ["alpha", { ok: false, timedOut: true, stdout: "", stderr: "", exitCode: null }, 5, 7_497_000]],
  ["augurOutcome", ["alpha", { ok: true, stdout: JSON.stringify({ runId: "r1", summary: { total: 1, passed: 1, failed: 0 }, status: "passed" }), stderr: "", exitCode: 0 }, 9, 60_000]],
  ["augurOutcome", ["alpha", { ok: false, stdout: JSON.stringify({ runId: "r2", summary: { passed: 1 }, status: "broken", durationMs: null }), stderr: "e", exitCode: 1 }, 9, 60_000]],
  ["augurOutcome", ["alpha", { ok: true, stdout: JSON.stringify({ runId: "", summary: {} }), stderr: "", exitCode: 0 }, 9, 60_000]],
  ["augurOutcome", ["alpha", { ok: true, stdout: "  \n", stderr: "", exitCode: 0 }, 9, 60_000]],
  ["augurOutcome", ["alpha", { ok: false, stdout: "", stderr: "", exitCode: 3 }, 9, 60_000]],
  ["augurOutcome", ["alpha", { ok: false, stdout: "boom", stderr: "bad", exitCode: 2 }, 9, 60_000]],
  ["augurOutcome", ["alpha", { ok: false, stdout: "", stderr: "", exitCode: null }, 9, 60_000]],
  ["registeredTestEnvironment", [productionEnv]],
  ["registeredTestEnvironment", [{ Revisor_Merge_Repositories_Root: "/merge", REVISOR_MERGE_REPOSITORIES_ROOTS: "keep", PATH: "/bin" }]],
  ["registeredTestEnvironment", [{ node_env: "production", NPM_CONFIG_OMIT: "peer dev", npm_config_only: "prod", "revısor_db_role": "worker", Revisor_Kvs: "1", my_kvs_url: "redis://x", XDATABASE_URL: "keep", PGPASSFILE: "/p" }]],
  ["withoutDbAccess", [productionEnv]],
  ["withoutDbCredentials", [productionEnv]],
  ["testDatabaseEnvironment", [productionEnv]],
  ["testDatabaseEnvironment", [{ test_database_url: "postgres://lower.invalid/db", TEST_KVS_URL: "redis://kvs.invalid" }]],
  ["augurBusPlanner", [`${ROOT}/ledger`, ["busy", "alpha", "none", "e", "Busy"]]],
  ["augurBusPlanner", [`${ROOT}/plain`, ["busy"]]],
  ["experienceEvidenceFor", [{ worktreePath: `${ROOT}/ledger`, headSha: "HEADSHA", runIds: [] }]],
  ["experienceEvidenceFor", [{ worktreePath: `${ROOT}/ledger`, headSha: "HEADSHA", runIds: ["run-db", null, 7] }]],
  ["experienceEvidenceFor", [{ worktreePath: `${ROOT}/ledger`, headSha: "OTHER", runIds: ["run-alpha"] }]],
  ["experienceEvidenceFor", [{ worktreePath: `${ROOT}/plain`, headSha: "HEADSHA" }]],
  ["changedSourcePaths", [`${ROOT}/proj`, projBase]],
  ["changedSourcePaths", [`${ROOT}/proj`, "-x"]],
  ["changedSourcePaths", [`${ROOT}/proj`, "no-such-ref"]],
  ["resolveAnatomiaCli", [""]],
  ["resolveAnatomiaCli", [null]],
  ["resolveAnatomiaCli", [`${ROOT}/nowhere`]],
  ["resolveAnatomiaCli", [`${ROOT}/anatomia`]],

  ["runRegisteredTests", [{ worktreePath: `${ROOT}/proj`, testCases: [], env: baseEnv }]],
  ["runRegisteredTests", [{ worktreePath: `${ROOT}/proj`,
    testCases: [tests.pass, tests.fail, tests.envDb, tests.envPlain, tests.big, tests.silent, tests.missing, tests.pwd],
    env: productionEnv, databaseEnv: { TEST_DATABASE_URL: "postgres://test.invalid/db" } }]],
  ["runRegisteredTests", [{ worktreePath: `${ROOT}/proj`, testCases: [tests.pass, tests.escape, tests.fail], env: baseEnv }]],
  ["runRegisteredTests", [{ worktreePath: `${ROOT}/proj`, platform: "win32",
    testCases: [{ name: "submodules", command: "git", args: ["submodule", "update", "--init"], cwd: ".", timeoutMs: 60_000 }],
    env: { ...baseEnv, PATH: `${ROOT}/fakegit:${basePath}` } }]],
  ["runPlannedTests", [{ worktreePath: `${ROOT}/proj`, testCases: [], plan, env: baseEnv }]],
  ["runPlannedTests", [{ worktreePath: `${ROOT}/proj`, testCases: [tests.pass, tests.fail, tests.envPlain], plan, env: productionEnv }]],
  ["runPlannedTests", [{ worktreePath: `${ROOT}/proj`, testCases: [tests.envPlain], plan: { testSelection: { selected: [], skipped: [] } }, env: baseEnv }]],
  ["runPlannedTests", [{ worktreePath: `${ROOT}/proj`, testCases: [tests.pass], plan: null, env: baseEnv }]],
  ["runPlannedTests", [{ worktreePath: `${ROOT}/ledger`, testCases: [tests.installOk, tests.pass, tests.fail], plan,
    targetDomains: ["alpha", { name: " beta " }, "gamma", "delta", "epsilon", "zeta", "busy", "alpha", { id: 1 }, "  "],
    headSha: "HEADSHA", augurFolder: `${ROOT}/augur`, augurBlockTimeoutMs: 60_000, env: productionEnv }]],
  ["runPlannedTests", [{ worktreePath: `${ROOT}/ledger`, testCases: [tests.installOk, tests.setupFail, tests.pass], plan,
    targetDomains: ["alpha"], augurFolder: `${ROOT}/augur`, env: baseEnv }]],
  ["runPlannedTests", [{ worktreePath: `${ROOT}/ledger`, testCases: [tests.pass], plan, targetDomains: ["alpha", "beta"],
    augurFolder: `${ROOT}/nowhere`, env: baseEnv }]],
  ["runPlannedTests", [{ worktreePath: `${ROOT}/ledger`, testCases: [tests.pass], plan, targetDomains: [], augurFolder: `${ROOT}/augur`, env: baseEnv }]],
  ["runPlannedTests", [{ worktreePath: `${ROOT}/ledger`, testCases: [tests.pass, tests.fail],
    plan: { ...plan, changeProfile: { codeDomainRequired: false } }, targetDomains: [], augurFolder: `${ROOT}/augur`, env: baseEnv }]],
  ["runPlannedTests", [{ worktreePath: `${ROOT}/ledger`, testCases: [tests.pass], plan, targetDomains: ["slow"],
    augurFolder: `${ROOT}/augur`, augurBlockTimeoutMs: 1500, env: baseEnv }]],

  ["runCppCodeChecks", [codeOptions()]],
  ["runCppCodeChecks", [codeOptions({ FAKE_ANATOMIA: "clean" })]],
  ["runCppCodeChecks", [codeOptions({ FAKE_ANATOMIA: "invalid" })]],
  ["runCppCodeChecks", [codeOptions({ FAKE_ANATOMIA: "crash" })]],
  ["runCppCodeChecks", [codeOptions({ FAKE_ANATOMIA: "text" })]],
  ["runCppCodeChecks", [{ ...codeOptions(), anatomiaFolder: `${ROOT}/nowhere` }]],
  ["runCppCodeChecks", [{ ...codeOptions(), anatomiaFolder: "" }]],
  ["runCppCodeChecks", [{ ...codeOptions(), mergeBase: null }]],
  ["runCppCodeChecks", [{ ...codeOptions(), mergeBase: "no-such-ref" }]],
  ["runCppCodeChecks", [{ ...codeOptions(), worktreePath: `${ROOT}/plain`, mergeBase: plainBase }]],
  ["runCppCodeChecks", [{ ...codeOptions(), worktreePath: `${ROOT}/plain`, mergeBase: null }]],
  ["runNativeDependencyCheck", [{ worktreePath: `${ROOT}/proj`, mergeBase: projBase }]],
  ["runNativeDependencyCheck", [{ worktreePath: `${ROOT}/proj`, mergeBase: null }]],
  ["runNativeDependencyCheck", [{ worktreePath: `${ROOT}/plain`, mergeBase: plainBase }]],
  ["runCppCheckedTests", [{ ...codeOptions({ FAKE_ANATOMIA: "clean" }), testCases: [tests.pass], plan }]],
  ["runSecurePlannedTests", [{ ...codeOptions(), testCases: [tests.pass, tests.fail], plan }]],
  ["runSecurePlannedTests", [{ worktreePath: `${ROOT}/plain`, mergeBase: plainBase, anatomiaFolder: `${ROOT}/anatomia`,
    testCases: [tests.pass], plan: null, env: baseEnv }]],
  ["runSecurePlannedTests", [{ worktreePath: `${ROOT}/unsafe`, mergeBase: unsafeBase, anatomiaFolder: `${ROOT}/anatomia`,
    testCases: [tests.pass], plan: null, env: baseEnv }]],
  ["runSecurePlannedTests", [{ worktreePath: `${ROOT}/unsafe`, mergeBase: null, testCases: [tests.pass], plan: null, env: baseEnv }]],
];

const native = new NativeSide();
let passed = 0;
const failures = [];

for (const [index, [name, callArgs]] of steps.entries()) {
  const outcomes = {};
  for (const [side, root] of Object.entries(sides)) {
    const filled = fill(callArgs, root);
    const outcome = side === "node" ? await nodeCall(name, filled) : await native.call(name, filled);
    outcomes[side] = mask(outcome, root);
  }
  const same = JSON.stringify(outcomes.node) === JSON.stringify(outcomes.native);
  if (same) passed += 1;
  else failures.push({ index, label: name, node: outcomes.node, native: outcomes.native });
  if (show) console.log(`${same ? "ok  " : "DIFF"} #${index} ${name} ${JSON.stringify(outcomes.node).slice(0, 200)}`);
}
native.close();

const total = passed + failures.length;
for (const failure of failures) {
  console.error(`DIFF #${failure.index} ${failure.label}\n  node:   ${JSON.stringify(failure.node)}\n  native: ${JSON.stringify(failure.native)}`);
}
console.log(`checks parity: ${passed}/${total} steps match`);
rmSync(work, { recursive: true, force: true });
process.exit(failures.length === 0 ? 0 : 1);
