#!/usr/bin/env node
// Stage 5b parity for the review worker's tools that are not registered tests: Anatomia (PR analysis,
// the first project analysis, the project orphan count and the front review gate), codex-security, the
// LLM reviewer launch (model roles, the codex sandbox and WSL runtime, the Claude capacity log, the
// auxiliary fallback, the failure summary) and the prompt and report it reads and writes.
//
// One fixture (fake claude / codex / codex-security executables on PATH, a fake Anatomia folder and
// checkouts that pick each fake's behaviour) is copied twice. The same calls go to the Node modules on
// one copy and to `revisor-native review-tools` on the other. Every fake appends what it was given
// (argv, the environment it reads, the first line of its input) to <root>/records.jsonl, and each
// step compares the value, the error and those records. Each side's root compares as <root>, a UUID as
// <uuid> and a scratch directory suffix as <tmp>.
//
//   node native/tests/parity/review-tools-parity.mjs --bin <build>/revisor-native
import { spawn } from "node:child_process";
import { chmodSync, cpSync, existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_") || name.startsWith("LUDIARS_") || name.startsWith("ANATOMIA_")
    || name.toUpperCase() === "CODEX_SECURITY_STATE_DIR") delete process.env[name];
}
const work = mkdtempSync(join(tmpdir(), "revisor-review-tools-parity-"));
const fakeBin = join(work, "fake-bin");
Object.assign(process.env, {
  HOME: join(work, "home"),
  PATH: `${fakeBin}:${dirname(process.execPath)}:${process.env.PATH}`,
  // Role names resolve through these instead of a Concordia role map (none exists under HOME).
  LUDIARS_ONESHOT_MODEL_SOL: "example-sol-model",
  LUDIARS_ONESHOT_MODEL_LUNA: "example-luna-model",
  LUDIARS_ONESHOT_MODEL_SONNET: "claude-example-sonnet",
  REVISOR_ANATOMIA_MODEL: "sonnet",
  // A second spelling of the scanner's state variable, which the scan must drop.
  Codex_Security_State_Dir: "/shared/state",
  // The C++ side finds lib/lapilli and Node from these.
  REVISOR_NODE_ROOT: repoRoot,
  REVISOR_NODE: process.execPath,
});
const imports = process.execArgv.flatMap((arg, i, all) => (arg === "--import" ? [all[i + 1]] : arg.startsWith("--import=") ? [arg.slice(9)] : []));
if (imports.length > 0) {
  process.env.NODE_OPTIONS = imports.map((spec) => `--import=${pathToFileURL(resolve(spec)).href}`).join(" ");
}
mkdirSync(process.env.HOME, { recursive: true });

const anatomia = await load("src/anatomia.mjs");
const orphans = await load("src/project-orphans.mjs");
const gate = await load("src/anatomia-review-gate.mjs");
const security = await load("src/security-scan.mjs");
const reviewer = await load("src/reviewer.mjs");
const runtime = await load("src/codex-runtime.mjs");
const capacity = await load("src/claude-capacity.mjs");
const forced = await load("src/forced-review-model.mjs");
const failure = await load("src/reviewer-failure.mjs");
const prompt = await load("src/reviewer-prompt.mjs");
const antipatterns = await load("src/antipattern-review.mjs");
const report = await load("src/review-report.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
const show = process.env.PARITY_SHOW === "1";

function write(path, text) {
  mkdirSync(dirname(path), { recursive: true });
  writeFileSync(path, text);
}

// ---- the fakes (shared by both sides; they find the side's root from their working directory) ----

const recorder = `
import { appendFileSync, existsSync, readFileSync } from "node:fs";
import { dirname, join } from "node:path";
export function record(entry) {
  appendFileSync(join(dirname(process.cwd()), "records.jsonl"), JSON.stringify(entry) + "\\n");
}
export function modeFile(name, fallback) {
  const path = join(process.cwd(), name);
  return existsSync(path) ? readFileSync(path, "utf8").trim() : fallback;
}
export async function readInput() {
  let input = "";
  if (process.stdin.isTTY) return input;
  for await (const chunk of process.stdin) input += chunk;
  return input;
}
`;
write(join(fakeBin, "recorder.mjs"), recorder);
function fake(name, body) {
  write(join(fakeBin, name), `#!/usr/bin/env node\nimport { record, modeFile, readInput } from ${JSON.stringify(pathToFileURL(join(fakeBin, "recorder.mjs")).href)};\n${body}\n`);
  chmodSync(join(fakeBin, name), 0o755);
}

// claude / codex: the first line of the prompt ("MODE:<mode>") picks the behaviour.
const llmBody = (tool) => `
const argv = process.argv.slice(2);
const input = await readInput();
const mode = (input.split("\\n")[0].match(/^MODE:(\\S+)/) ?? [])[1] ?? "ok";
record({ tool: ${JSON.stringify(tool)}, argv, mode, inputLines: input.split("\\n").length, sandbox: process.env.REVISOR_CODEX_SANDBOX ?? null });
if (mode === "ok") { process.stdout.write("review done by ${tool}\\n"); process.exit(0); }
if (mode === "fail") { process.stderr.write("something broke\\n"); process.exit(3); }
if (mode === "ratelimit") { process.stderr.write("Error: rate_limit exceeded (429)\\n"); process.exit(1); }
if (mode === "codexcapacity" && ${JSON.stringify(tool)} === "codex") { process.stdout.write("You've hit your limit\\n"); process.exit(1); }
if (mode === "codexcapacity") { process.stdout.write("fallback ok\\n"); process.exit(0); }
if (mode === "silentlimit" || mode === "silentfail") {
  const index = argv.indexOf("--session-id");
  if (${JSON.stringify(tool)} === "claude" && index !== -1 && mode === "silentlimit") {
    const { mkdirSync, writeFileSync } = await import("node:fs");
    const { join } = await import("node:path");
    const dir = join(process.env.HOME, ".claude", "projects", process.cwd().replace(/[:\\\\/]/g, "-"));
    mkdirSync(dir, { recursive: true });
    writeFileSync(join(dir, argv[index + 1] + ".jsonl"), '{"type":"start"}\\nnot json\\n{"error":"rate_limit","apiErrorStatus":429}\\n');
  }
  process.stderr.write("  exited  \\n");
  process.exit(1);
}
process.exit(9);
`;
fake("claude", llmBody("claude"));
fake("codex", llmBody("codex"));

// codex-security: <worktree>/.fake-security picks the behaviour.
fake("codex-security", `
const argv = process.argv.slice(2);
const mode = modeFile(".fake-security", "pass");
const outIndex = argv.indexOf("--output-dir");
const state = process.env.CODEX_SECURITY_STATE_DIR;
const { existsSync } = await import("node:fs");
record({
  tool: "codex-security", argv, mode,
  stateDirExists: Boolean(state) && existsSync(state),
  outputDirExists: outIndex !== -1 && existsSync(argv[outIndex + 1]),
  stateDiffersFromOutput: state !== argv[outIndex + 1],
  otherSpelling: process.env.Codex_Security_State_Dir ?? null,
});
const long = "x".repeat(300);
if (mode === "pass") process.exit(0);
if (mode === "findings") {
  process.stdout.write(JSON.stringify({ findings: { findings: [
    { severity: "HIGH", title: "  SQL injection  ", path: "src/db.js", startLine: 12, snippet: "secret" },
    { severity: "low", rule: "noise", file: "a.js", line: 1 },
    { severity: "critical", name: long, location: { file: "  ", path: "src/x.js", startLine: 4.5, line: 7 } },
    { severity: "weird", rule: "unranked", location: [] },
    { severity: 5, rule: "", title: null, name: "named" },
    null, "text", [1, 2],
  ] } }));
  process.exit(1);
}
if (mode === "results") { process.stdout.write(JSON.stringify({ results: [{ severity: "medium", rule: "m" }] })); process.exit(1); }
if (mode === "low-only") { process.stdout.write(JSON.stringify({ findings: [{ severity: "low", rule: "l" }] })); process.exit(1); }
if (mode === "unreadable") { process.stdout.write("not json"); process.exit(1); }
if (mode === "error") { process.stderr.write("budget exhausted\\n"); process.exit(2); }
process.exit(0);
`);

// Anatomia: <cwd>/.fake-anatomia picks the behaviour.
const anatomiaDir = join(work, "fixture", "anatomia");
write(join(anatomiaDir, "bin", "anatomia.mjs"), `
import { record, modeFile } from ${JSON.stringify(pathToFileURL(join(fakeBin, "recorder.mjs")).href)};
const argv = process.argv.slice(2);
const mode = modeFile(".fake-anatomia", "ok");
record({ tool: "anatomia", argv, mode, model: process.env.ANATOMIA_LLM_MODEL ?? null, cache: process.env.ANATOMIA_CACHE ?? null });
const out = (value) => process.stdout.write(typeof value === "string" ? value : JSON.stringify(value));
const [command, sub] = argv;
if (command === "project" && sub === "list") {
  if (mode === "list-broken") { out("{"); process.exit(0); }
  if (mode === "list-fail") { process.stderr.write("  \\n"); out("listing failed\\n"); process.exit(2); }
  const projects = mode === "known" ? [{ id: "p-1", rootPath: process.cwd().replace(/known$/, "KNOWN") + "//" }, { id: "p-0", rootPath: "/elsewhere" }] : [];
  out({ projects });
} else if (command === "project" && sub === "add") {
  out({ id: "p-new", name: argv[2] });
} else if (command === "project" && sub === "analyze") {
  if (mode === "analyze-fail") { process.stderr.write("analyze broke\\n"); process.exit(1); }
  out({ project: argv[2], functions: 3 });
} else if (command === "pr-review") {
  const enforced = argv.includes("--enforce-dual-layer-domain-gate");
  if (mode === "pr-fail") { process.stderr.write("pr broke\\n"); process.exit(1); }
  if (mode === "pr-text") { out("nope"); process.exit(0); }
  const analysis = {
    domain: { hasTargetDomain: mode !== "no-domain", targetDomains: [{ name: "alpha" }], unassignedAnchors: [], dualLayer: { blocking: mode === "dual-block" } },
    quality: { changedFunctions: [{ name: "f" }], changedOrphans: [], complexity: { score: 10, functions: 1 } },
    architecture: { verify: { pass: true, gates: [] }, changedViolations: mode === "violations"
      ? Array.from({ length: 22 }, (_, i) => (i % 3 === 0 ? { rule: "r" + i } : i % 3 === 1 ? { message: "m" + i } : {}))
      : [] },
  };
  out(analysis);
  if (mode === "dual-block" && enforced) process.exit(1);
} else if (command === "review") {
  if (mode === "orphans-fail") process.exit(1);
  if (mode === "orphans-text") { out("x"); process.exit(0); }
  if (mode === "orphans-bad") { out({ summary: { orphans: -1 } }); process.exit(0); }
  out({ summary: { orphans: 17 } });
} else {
  process.exit(5);
}
`);

// The checkouts (plain directories: these tools only read their working directory).
const fixture = join(work, "fixture");
const repoModes = {
  repo: {},
  known: { ".fake-anatomia": "known" },
  listbroken: { ".fake-anatomia": "list-broken" },
  listfail: { ".fake-anatomia": "list-fail" },
  analyzefail: { ".fake-anatomia": "analyze-fail" },
  prfail: { ".fake-anatomia": "pr-fail" },
  prtext: { ".fake-anatomia": "pr-text" },
  nodomain: { ".fake-anatomia": "no-domain" },
  dualblock: { ".fake-anatomia": "dual-block" },
  violations: { ".fake-anatomia": "violations" },
  orphansfail: { ".fake-anatomia": "orphans-fail" },
  orphanstext: { ".fake-anatomia": "orphans-text" },
  orphansbad: { ".fake-anatomia": "orphans-bad" },
  secfindings: { ".fake-security": "findings" },
  secresults: { ".fake-security": "results" },
  seclow: { ".fake-security": "low-only" },
  secunread: { ".fake-security": "unreadable" },
  secerror: { ".fake-security": "error" },
};
for (const [dir, files] of Object.entries(repoModes)) {
  mkdirSync(join(fixture, dir), { recursive: true });
  for (const [name, text] of Object.entries(files)) write(join(fixture, dir, name), `${text}\n`);
}
mkdirSync(join(fixture, "home"), { recursive: true });

const sides = { node: join(work, "node"), native: join(work, "native") };
for (const root of Object.values(sides)) cpSync(fixture, root, { recursive: true });

// ---- the two sides ----

class NativeSide {
  constructor() {
    this.child = spawn(bin, ["review-tools"], { stdio: ["pipe", "pipe", "pipe"] });
    this.child.stderr.resume();
    this.lines = createInterface({ input: this.child.stdout })[Symbol.asyncIterator]();
  }
  async call(name, callArgs) {
    this.child.stdin.write(`${JSON.stringify({ call: name, args: callArgs })}\n`);
    const { value, done } = await this.lines.next();
    if (done) throw new Error("revisor-native review-tools exited");
    return JSON.parse(value);
  }
  close() { this.child.stdin.end(); }
}

const silentLog = () => {};
const nodeCalls = {
  ensureInitialAnalysis: (options) => anatomia.ensureInitialAnalysis(options),
  analyzePr: (options) => anatomia.analyzePr(options),
  analyzeProjectOrphans: (options) => orphans.analyzeProjectOrphans(options),
  evaluateAnatomiaReviewGate: (options) => gate.evaluateAnatomiaReviewGate(options),
  runAnatomiaReviewGate: (options) => gate.runAnatomiaReviewGate({
    ...options, resolveCli: anatomia.resolveAnatomiaCli, analyze: anatomia.analyzePr,
  }),
  skippedSecurityScan: (reason) => security.skippedSecurityScan(reason),
  runSecurityScan: (options) => security.runSecurityScan(options),
  codexRuntimeConfig: (...a) => runtime.codexRuntimeConfig(...a),
  codexSandboxMode: (...a) => runtime.codexSandboxMode(...a),
  codexSandboxArgs: (...a) => runtime.codexSandboxArgs(...a),
  windowsPathToWslPath: (...a) => runtime.windowsPathToWslPath(...a),
  quoteWslBinary: (...a) => runtime.quoteWslBinary(...a),
  posixShellQuote: (...a) => runtime.posixShellQuote(...a),
  wslLauncherEnv: (...a) => runtime.wslLauncherEnv(...a),
  buildWslCodexArgs: (...a) => runtime.buildWslCodexArgs(...a),
  resolveWslModelArgs: (...a) => runtime.resolveWslModelArgs(...a),
  runCodexAwareCli: (...a) => runtime.runCodexAwareCli(...a),
  modelForPurpose: (...a) => reviewer.modelForPurpose(...a),
  reviewerInvocation: (...a) => reviewer.reviewerInvocation(...a),
  reviewerForProvider: (...a) => reviewer.reviewerForProvider(...a),
  alternateReviewer: (...a) => reviewer.alternateReviewer(...a),
  reviewerCapacityUnavailable: (...a) => reviewer.reviewerCapacityUnavailable(...a),
  forcedReviewerFor: (...a) => forced.forcedReviewerFor(...a),
  configuredForcedReviewModel: (...a) => forced.configuredForcedReviewModel(...a),
  claudeSessionLogPath: (...a) => capacity.claudeSessionLogPath(...a),
  claudeSessionCapacityUnavailable: (...a) => capacity.claudeSessionCapacityUnavailable(...a),
  runReviewer: (options) => reviewer.runReviewer(options, { log: silentLog }),
  reviewerFailureSummary: (...a) => failure.reviewerFailureSummary(...a),
  reviewerFailureError: (stage, result) => failure.reviewerFailureError(stage, result, { log: silentLog }).message,
  domainInstruction: (...a) => prompt.domainInstruction(...a),
  buildReviewerPrompt: (...a) => prompt.buildReviewerPrompt(...a),
  antipatternInstruction: (...a) => antipatterns.antipatternInstruction(...a),
  antipatternFindings: (...a) => antipatterns.antipatternFindings(...a),
  antipatternReportBlock: (...a) => antipatterns.antipatternReportBlock(...a),
  redactedReviewerOutput: (...a) => report.redactedReviewerOutput(...a),
  reviewBlockLines: (...a) => report.reviewBlockLines(...a),
  createReviewReport: (...a) => report.createReviewReport(...a),
  updateReviewReport: (...a) => report.updateReviewReport(...a),
  reviewReportEntry: (...a) => report.reviewReportEntry(...a),
  finalReviewReportEntry: (...a) => report.finalReviewReportEntry(...a),
};

async function nodeCall(name, callArgs) {
  try {
    const value = await nodeCalls[name](...callArgs);
    return { value: value === undefined ? null : JSON.parse(JSON.stringify(value)) };
  } catch (error) {
    return { error: { name: error?.name ?? "Error", message: error?.message ?? String(error) } };
  }
}

function takeRecords(root) {
  const path = join(root, "records.jsonl");
  if (!existsSync(path)) return [];
  const records = readFileSync(path, "utf8").split("\n").filter(Boolean).map((line) => JSON.parse(line));
  rmSync(path);
  return records;
}

// ---- steps ----

const ROOT = "$root";
const fill = (value, root) => JSON.parse(JSON.stringify(value).replaceAll(ROOT, root));
const mask = (value, root) => JSON.parse(JSON.stringify(value)
  .replaceAll(root, "<root>")
  .replaceAll(root.replace(/[:\\/]/g, "-"), "<root-project>")
  .replace(/[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}/gi, "<uuid>")
  .replace(/(revisor-security-(?:scan|state)-)[A-Za-z0-9]{6}/g, "$1<tmp>"));

const cli = `${ROOT}/anatomia/bin/anatomia.mjs`;
const fullPlan = {
  stages: [
    { id: "security_review", run: true, reason: "code" },
    { id: "anatomia_code_analysis", run: false, reason: "small change" },
    { id: "anatomia_domain_review", run: true, reason: "domain" },
    { id: "tests", run: false, reason: "docs only" },
  ],
  changeProfile: { nativeSources: true },
};
const analysis = {
  domain: { hasTargetDomain: true, targetDomains: [{ name: "alpha" }], unassignedAnchors: [] },
  quality: { changedFunctions: [{ name: "f", anchor: "src/a.js#f" }], changedOrphans: [], complexity: { score: 10, functions: 1 } },
  architecture: { verify: { pass: true, gates: [] }, changedViolations: [] },
};
const noDomain = {
  domain: { hasTargetDomain: false, targetDomains: [], unassignedAnchors: [{ anchor: "src/a.js#f" }] },
  quality: { changedFunctions: [{ name: "f", anchor: "src/a.js#f" }], changedOrphans: [], complexity: { score: 10, functions: 1 } },
  architecture: { verify: { pass: true, gates: [] }, changedViolations: [] },
};
const noAnchors = {
  domain: { hasTargetDomain: false, targetDomains: [], unassignedAnchors: [] },
  quality: { changedFunctions: [], changedOrphans: [], complexity: { score: 0, functions: 0 } },
  architecture: { verify: { pass: true, gates: [] }, changedViolations: [] },
};
const failing = {
  domain: { hasTargetDomain: true, targetDomains: [], unassignedAnchors: [] },
  quality: { changedFunctions: [], changedOrphans: [{ name: "o" }], complexity: { score: 90, functions: 4 } },
  architecture: { verify: { pass: false, gates: [{ name: "layers", pass: false, message: "layer broken" }] },
    changedViolations: [{ message: "uses db from ui", rule: "layer" }, { rule: "only-rule" }, {}] },
};
const codeClass = { docsOnly: false, docsOrConfigOnly: false, codeDomainRequired: true };
const perspective = {
  status: "fresh",
  fetchedAt: "2026-12-01T00:00:00Z",
  items: [
    { id: "AP01", title: "Silent failure", detect: "catch without report", fix: "report it", extra: "dropped" },
    { id: "AP-2b", title: "Modal trap", detect: "modal", fix: "esc" },
  ],
  skipped: 2,
};
const reviewerOutput = [
  "Summary line",
  "  [AP01] src/a.js:3 — swallowed error [AP01] again [AP-2b] and [AP99] unknown  ",
  `[AP01]${"y".repeat(500)}`,
  "[AP] [AP-2b] trailing",
  `[AP${"1".repeat(41)}] too long`,
].join("\r\n");
const request = { repository: "LUDIARS/example", number: 42, baseRef: "main" };
const leakage = { totalFindings: 1, findings: [{ file: "a.env", line: 2, rule: "token" }] };
const at = "2026-12-01T00:00:00Z";
// A token-shaped line is built here so no such text sits in the repository.
const fakeToken = ["gh", "p_", "B".repeat(36)].join("");
const ciRuns = [
  { domain: "alpha", passed: 3, failed: 1, durationMs: 120, runId: "run-1", experience: { status: "recorded", count: 4 } },
  { domain: "beta", passed: "2", failed: Infinity, runId: null },
  { name: "unit" },
];
const settings = (extra = {}) => ({
  securityScanEnabled: true,
  securityFailOnSeverity: "high",
  securityMaxCostUsd: 2.5,
  securityScanEffort: "medium",
  securityScanModel: "",
  reviewScratchRoot: `${ROOT}/scratch`,
  ...extra,
});
const sid = "123e4567-e89b-42d3-a456-426614174000";

const steps = [
  // Anatomia
  ["ensureInitialAnalysis", [{ cliPath: cli, repoPath: `${ROOT}/repo`, repository: "LUDIARS/Example-Repo" }]],
  ["ensureInitialAnalysis", [{ cliPath: cli, repoPath: `${ROOT}/known`, repository: "LUDIARS/known" }]],
  ["ensureInitialAnalysis", [{ cliPath: cli, repoPath: `${ROOT}/listbroken`, repository: "x" }]],
  ["ensureInitialAnalysis", [{ cliPath: cli, repoPath: `${ROOT}/listfail`, repository: "x" }]],
  ["ensureInitialAnalysis", [{ cliPath: cli, repoPath: `${ROOT}/analyzefail`, repository: "x/y" }]],
  ["analyzePr", [{ cliPath: cli, cwd: `${ROOT}/repo`, base: "abc123" }]],
  ["analyzePr", [{ cliPath: cli, cwd: `${ROOT}/repo`, base: "abc123", enforceDualLayerDomainGate: true, includeProjectOrphans: true }]],
  ["analyzePr", [{ cliPath: cli, cwd: `${ROOT}/prfail`, base: "abc123" }]],
  ["analyzePr", [{ cliPath: cli, cwd: `${ROOT}/prtext`, base: "abc123" }]],
  ["analyzePr", [{ cliPath: cli, cwd: `${ROOT}/dualblock`, base: "abc123", enforceDualLayerDomainGate: true }]],
  ["analyzePr", [{ cliPath: cli, cwd: `${ROOT}/dualblock`, base: "abc123" }]],
  ["analyzePr", [{ cliPath: cli, cwd: `${ROOT}/orphansfail`, base: "b", includeProjectOrphans: true }]],
  ["analyzePr", [{ cliPath: cli, cwd: `${ROOT}/orphanstext`, base: "b", includeProjectOrphans: 1 }]],
  ["analyzePr", [{ cliPath: cli, cwd: `${ROOT}/orphansbad`, base: "b", includeProjectOrphans: true }]],
  ["analyzeProjectOrphans", [{ cliPath: cli, cwd: `${ROOT}/repo`, env: { PATH: process.env.PATH, HOME: `${ROOT}/home` } }]],
  ["evaluateAnatomiaReviewGate", [{ analysis, cliPath: cli, plan: fullPlan, classification: codeClass }]],
  ["evaluateAnatomiaReviewGate", [{ analysis: failing, cliPath: cli, classification: codeClass }]],
  ["evaluateAnatomiaReviewGate", [{ analysis: noDomain, cliPath: cli, plan: null, classification: codeClass }]],
  ["evaluateAnatomiaReviewGate", [{ analysis: noDomain, classification: { docsOnly: true, docsOrConfigOnly: true, codeDomainRequired: false } }]],
  ["runAnatomiaReviewGate", [{ enabled: false, anatomiaFolder: `${ROOT}/anatomia`, cwd: `${ROOT}/repo`, base: "b" }]],
  ["runAnatomiaReviewGate", [{ enabled: true, anatomiaFolder: `${ROOT}/anatomia`, cwd: `${ROOT}/repo`, base: "b", plan: fullPlan, classification: codeClass }]],
  ["runAnatomiaReviewGate", [{ enabled: true, anatomiaFolder: `${ROOT}/anatomia`, cwd: `${ROOT}/violations`, base: "b", classification: codeClass }]],
  ["runAnatomiaReviewGate", [{ enabled: true, anatomiaFolder: `${ROOT}/missing`, cwd: `${ROOT}/repo`, base: "b", classification: codeClass }]],
  ["runAnatomiaReviewGate", [{ enabled: true, anatomiaFolder: `${ROOT}/anatomia`, cwd: `${ROOT}/prfail`, base: "b", classification: codeClass }]],
  ["runAnatomiaReviewGate", [{ enabled: 1, anatomiaFolder: `${ROOT}/anatomia`, cwd: `${ROOT}/repo`, base: "b" }]],

  // codex-security
  ["skippedSecurityScan", ["no diff"]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/repo`, diffBase: "base1", settings: settings({ securityScanEnabled: false }) }]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/repo`, diffBase: "base1", settings: settings() }]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/secfindings`, diffBase: "base1", settings: settings({ securityScanModel: "sol" }) }]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/secfindings`, diffBase: "base1", settings: settings({ securityFailOnSeverity: "Critical" }) }]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/secfindings`, diffBase: "base1", settings: settings({ securityFailOnSeverity: "bogus" }) }]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/secresults`, diffBase: "base1", settings: settings({ securityFailOnSeverity: "medium" }) }]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/seclow`, diffBase: "base1", settings: settings() }]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/secunread`, diffBase: "base1", settings: settings() }]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/secerror`, diffBase: "base1", settings: settings() }]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/repo`, diffBase: "base1", settings: settings({ securityScanModel: "gpt bad model" }) }]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/repo`, diffBase: "base1", settings: settings({ securityScanModel: "astra" }) }]],
  ["runSecurityScan", [{ worktreePath: `${ROOT}/repo`, diffBase: "base1", settings: settings({ securityFailOnSeverity: undefined }) }]],

  // the codex runtime
  ["codexRuntimeConfig", [{}]],
  ["codexRuntimeConfig", [{ REVISOR_CODEX_RUNTIME: " wsl ", REVISOR_CODEX_WSL_DISTRO: "Debian", REVISOR_CODEX_WSL_USER: " ", REVISOR_CODEX_WSL_BINARY: "/opt/codex" }]],
  ["codexRuntimeConfig", [{ REVISOR_CODEX_RUNTIME: "WSL" }]],
  ["codexSandboxMode", [{}]],
  ["codexSandboxMode", [{ REVISOR_CODEX_SANDBOX: "off" }]],
  ["codexSandboxArgs", [true, {}, "linux"]],
  ["codexSandboxArgs", [false, {}, "linux"]],
  ["codexSandboxArgs", [true, { REVISOR_CODEX_SANDBOX: "danger-full-access" }, "linux"]],
  ["codexSandboxArgs", [true, { REVISOR_CODEX_SANDBOX: "danger-full-access" }, "win32"]],
  ["codexSandboxArgs", [true, { REVISOR_CODEX_SANDBOX: "danger-full-access", REVISOR_CODEX_RUNTIME: "wsl" }, "win32"]],
  ["windowsPathToWslPath", ["E:\\work\\repo"]],
  ["windowsPathToWslPath", ["c:/Users//me/"]],
  ["windowsPathToWslPath", ["D:\\"]],
  ["windowsPathToWslPath", ["\\\\server\\share"]],
  ["windowsPathToWslPath", ["E:\\a\nb"]],
  ["quoteWslBinary", ["$HOME/.local/bin/codex"]],
  ["quoteWslBinary", ["~"]],
  ["quoteWslBinary", ["${HOME}/it's/codex"]],
  ["quoteWslBinary", ["~user/codex"]],
  ["quoteWslBinary", ["$HOMEDIR/codex"]],
  ["posixShellQuote", ["it's a 'test'"]],
  ["posixShellQuote", ["bad\nvalue"]],
  ["wslLauncherEnv", [{ PATH: "C:\\Windows", Path: "x", SystemRoot: "C:\\Windows", SECRET: "s", WSLENV: "SECRET/u", ComSpec: "cmd.exe" }]],
  ["buildWslCodexArgs", [{ args: ["exec", "--model", "m", "-"], cwd: "E:\\work\\repo", config: { distro: "Ubuntu", user: "ubuntu", binary: "$HOME/.local/bin/codex" }, sharedCliPath: "C:\\lapilli\\cli.js" }]],
  ["buildWslCodexArgs", [{ args: ["it's"], cwd: "E:\\w", config: { distro: "D", user: "u", binary: "/usr/bin/codex" }, sharedCliPath: "/srv/cli.js" }]],
  ["buildWslCodexArgs", [{ args: [], cwd: "/not/a/drive", config: { distro: "D", user: "u", binary: "codex" }, sharedCliPath: "/srv/cli.js" }]],
  ["resolveWslModelArgs", [["exec", "--model", "sol", "-"], { LUDIARS_ONESHOT_MODEL_SOL: "example-sol-model", HOME: `${ROOT}/home` }]],
  ["resolveWslModelArgs", [["exec", "-m", "", "-"], { HOME: `${ROOT}/home` }]],
  ["resolveWslModelArgs", [["exec", "--model=luna", "-"], { LUDIARS_ONESHOT_MODEL_LUNA: "example-luna-model", HOME: `${ROOT}/home` }]],
  ["resolveWslModelArgs", [["exec", "-"], { LUDIARS_ONESHOT_MODEL_SOL: "example-sol-model", HOME: `${ROOT}/home` }]],
  ["resolveWslModelArgs", [["-"], { LUDIARS_ONESHOT_MODEL_SOL: "example-sol-model", HOME: `${ROOT}/home` }]],
  ["resolveWslModelArgs", [["exec", "-"], { HOME: `${ROOT}/home` }]],
  ["runCodexAwareCli", [{ name: "codex", args: ["exec", "--model", "sol", "-"], cwd: `${ROOT}/repo`, stdin: "MODE:ok\nhello", timeoutMs: 60_000 }]],
  ["runCodexAwareCli", [{ name: "codex", args: ["exec", "-"], cwd: `${ROOT}/repo`, stdin: "MODE:fail", timeoutMs: 60_000, env: { PATH: process.env.PATH, HOME: `${ROOT}/home`, REVISOR_CODEX_RUNTIME: "wsl" } }, { platform: "linux" }]],
  ["runCodexAwareCli", [{ name: "codex", args: ["exec", "-"], cwd: "E:\\repo", stdin: "x", timeoutMs: 60_000, env: { REVISOR_CODEX_RUNTIME: "wsl", HOME: `${ROOT}/home` } }, { platform: "win32" }]],
  ["runCodexAwareCli", [{ name: "claude", args: ["--print"], cwd: `${ROOT}/repo`, stdin: "", timeoutMs: 60_000, env: { REVISOR_CODEX_RUNTIME: "bogus" } }]],
  ["runCodexAwareCli", [{ name: "no-such-cli-xyz", args: [], cwd: `${ROOT}/repo`, stdin: "", timeoutMs: 60_000 }]],

  // the reviewer
  ["modelForPurpose", ["claude-opus"]],
  ["modelForPurpose", ["codex-sol", "auxiliary"]],
  ["modelForPurpose", ["codex-sol", "chat"]],
  ["modelForPurpose", ["gemini"]],
  ["reviewerInvocation", ["claude-opus", { readOnly: true, sessionId: sid }]],
  ["reviewerInvocation", ["claude-opus", { effort: "high", forcedModel: "opus" }]],
  ["reviewerInvocation", ["codex-sol", { purpose: "auxiliary", forcedModel: "opus", env: {}, platform: "linux" }]],
  ["reviewerInvocation", ["codex-sol", { forcedModel: "gpt-5.2-sol", env: {}, platform: "linux" }]],
  ["reviewerInvocation", ["codex-sol", { forcedModel: "opus", env: {} }]],
  ["reviewerInvocation", ["codex-sol", { readOnly: true, env: { REVISOR_CODEX_SANDBOX: "danger-full-access" }, platform: "win32" }]],
  ["reviewerInvocation", ["gemini", {}]],
  ["reviewerForProvider", ["codex", "codex-sol", { oppositeModelReviewEnabled: true }]],
  ["reviewerForProvider", ["claude", "claude-opus", { oppositeModelReviewEnabled: true }]],
  ["reviewerForProvider", ["claude", "claude-opus"]],
  ["reviewerForProvider", [null, "claude-opus", { oppositeModelReviewEnabled: true }]],
  ["alternateReviewer", ["claude-opus"]],
  ["alternateReviewer", ["x"]],
  ["reviewerCapacityUnavailable", [{ ok: false, stdout: "", stderr: "HTTP 429 Too Many" }]],
  ["reviewerCapacityUnavailable", [{ ok: false, stdout: "code 4290", stderr: "" }]],
  ["reviewerCapacityUnavailable", [{ ok: false, stdout: "You have hit your limit", stderr: null }]],
  ["reviewerCapacityUnavailable", [{ ok: false, stdout: "RATE-LIMIT", stderr: "" }]],
  ["reviewerCapacityUnavailable", [{ ok: false, stdout: "ratelimited", stderr: "" }]],
  ["reviewerCapacityUnavailable", [{ ok: true, stdout: "quota", stderr: "" }]],
  ["reviewerCapacityUnavailable", [{ ok: false, stdout: "fine", stderr: "process timed out" }]],
  ["reviewerCapacityUnavailable", [null]],
  ["forcedReviewerFor", ["sol"]],
  ["forcedReviewerFor", ["gpt-5-sol"]],
  ["forcedReviewerFor", ["sonnet"]],
  ["forcedReviewerFor", [""]],
  ["configuredForcedReviewModel", [{ HOME: `${ROOT}/home` }]],
  ["claudeSessionLogPath", [{ cwd: `${ROOT}/repo`, sessionId: sid, home: `${ROOT}/home` }]],
  ["claudeSessionLogPath", [{ cwd: `${ROOT}/repo`, sessionId: "123E4567-E89B-12D3-B456-426614174000", home: "/h" }]],
  ["claudeSessionLogPath", [{ cwd: `${ROOT}/repo`, sessionId: "123e4567-e89b-62d3-a456-426614174000", home: "/h" }]],
  ["claudeSessionCapacityUnavailable", [{ cwd: `${ROOT}/repo`, sessionId: sid, home: `${ROOT}/home` }]],
  ["claudeSessionCapacityUnavailable", [{ cwd: `${ROOT}/repo`, sessionId: "bad", home: `${ROOT}/home` }]],
  ["runReviewer", [{ reviewer: "claude-opus", cwd: `${ROOT}/repo`, prompt: "MODE:ok\nreview this", timeoutMs: 60_000 }]],
  ["runReviewer", [{ reviewer: "codex-sol", cwd: `${ROOT}/repo`, prompt: "MODE:fail\nreview this", timeoutMs: 60_000, readOnly: true, effort: "high" }]],
  ["runReviewer", [{ reviewer: "codex-sol", cwd: `${ROOT}/repo`, prompt: "MODE:ok", timeoutMs: 60_000, forcedModel: "opus", forcedEffort: "max" }]],
  ["runReviewer", [{ reviewer: "claude-opus", cwd: `${ROOT}/repo`, prompt: "MODE:silentlimit", timeoutMs: 60_000 }]],
  ["runReviewer", [{ reviewer: "claude-opus", cwd: `${ROOT}/repo`, prompt: "MODE:silentfail", timeoutMs: 60_000 }]],
  ["runReviewer", [{ cwd: `${ROOT}/repo`, prompt: "MODE:codexcapacity", timeoutMs: 60_000, purpose: "auxiliary", forcedModel: "sol" }]],
  ["runReviewer", [{ reviewer: "claude-opus", cwd: `${ROOT}/repo`, prompt: "MODE:ratelimit", timeoutMs: 60_000, purpose: "auxiliary" }]],
  ["runReviewer", [{ reviewer: "codex-sol", cwd: `${ROOT}/repo`, prompt: "MODE:fail", timeoutMs: 60_000, purpose: "auxiliary" }]],
  ["reviewerFailureSummary", ["review", { reviewer: "codex-sol", exitCode: 1, stderr: "ETIMEDOUT here", stdout: "" }]],
  ["reviewerFailureSummary", ["investigation", { reviewer: "claude-opus", exitCode: 1.5, stderr: "Unauthorized", stdout: "429" }]],
  ["reviewerFailureSummary", ["other", { reviewer: "x", exitCode: 2, stderr: "", stdout: "Not logged in" }]],
  ["reviewerFailureSummary", ["review", { stderr: "spawn codex ENOENT" }]],
  ["reviewerFailureSummary", ["review", { stderr: "EPERM: operation" }]],
  ["reviewerFailureSummary", ["review", { stderr: "xEACCES", stdout: 5 }]],
  ["reviewerFailureSummary", ["review", null]],
  ["reviewerFailureError", ["investigation", { reviewer: "codex-sol", exitCode: 3, stderr: "overloaded" }]],
  ["reviewerFailureError", ["review", {}]],

  // the prompt
  ["domainInstruction", [{ analysis: noDomain }]],
  ["domainInstruction", [{ analysis: noDomain, docsOnly: true }]],
  ["domainInstruction", [{ analysis: noDomain, docsOnly: false, docsOrConfigOnly: true }]],
  ["domainInstruction", [{ analysis: noDomain, codeDomainRequired: false }]],
  ["domainInstruction", [{ analysis: noAnchors }]],
  ["domainInstruction", [{ analysis }]],
  ["buildReviewerPrompt", [{ request, analysis, authorContext: { provider: "codex", text: "session text" }, unifiedDiff: "diff --git a/x b/x", leakage, plan: fullPlan, antipatterns: perspective }]],
  ["buildReviewerPrompt", [{ request: { ...request, riskReassessment: true, riskReassessmentContext: { score: 80 } }, analysis: noDomain, unifiedDiff: "", leakage: undefined }]],
  ["buildReviewerPrompt", [{ request: { ...request, riskReassessment: true }, analysis: { big: "z".repeat(90_000) }, authorContext: { provider: null, text: "" }, unifiedDiff: "d", leakage, docsOnly: true, plan: { stages: [{ id: "a", run: true }] }, antipatterns: { status: "unavailable" } }]],
  ["buildReviewerPrompt", [{ request, unifiedDiff: "d", leakage }]],
  ["buildReviewerPrompt", [{ analysis, unifiedDiff: "d", leakage }]],
  ["buildReviewerPrompt", [{ request, analysis, unifiedDiff: "d", leakage, plan: { other: true } }]],
  ["antipatternInstruction", [perspective]],
  ["antipatternInstruction", [{ items: [] }]],
  ["antipatternInstruction", [null]],
  ["antipatternFindings", [reviewerOutput, perspective]],
  ["antipatternFindings", [42, perspective]],
  ["antipatternReportBlock", [perspective, reviewerOutput]],
  ["antipatternReportBlock", [{ ...perspective, status: "stale", reason: "timeout", skipped: 1.5 }]],
  ["antipatternReportBlock", [{ status: "unavailable" }]],
  ["antipatternReportBlock", [null]],

  // the report
  ["redactedReviewerOutput", [`ok\nGITHUB_TOKEN=${fakeToken}\nend`]],
  ["redactedReviewerOutput", ["   "]],
  ["redactedReviewerOutput", [null]],
  ["reviewBlockLines", [ciRuns]],
  ["reviewBlockLines", [[{ augurLedgerPresent: true }, { testSelectionMode: "registered-non-code" }]]],
  ["reviewBlockLines", [[{ augurLedgerPresent: true }, { experience: { status: "recorded" } }]]],
  ["reviewBlockLines", [null]],
  ["createReviewReport", [{ attemptId: "a1", headSha: "h1", at }]],
  ["createReviewReport", [{ attemptId: "a1", headSha: "h1", at: "2026-12-01 00:00:00", content: "x" }]],
  ["createReviewReport", [{ headSha: "h1", at }]],
  ["updateReviewReport", [
    { version: 1, attemptId: "a1", headSha: "h1", entries: [{ id: "review-queued", kind: "review" }, { id: "tests" }, null] },
    { id: "tests", kind: "check", label: { nested: `token ${fakeToken}` }, status: "passed", at: "2026-12-01T00:00:01.123Z", content: { lines: ["a", `GITHUB_TOKEN=${fakeToken}`] } },
  ]],
  ["updateReviewReport", [{ version: 1, attemptId: "a1", headSha: "h1", entries: [{ id: "x" }] }, { id: "y", at }, { headSha: "h2" }]],
  ["updateReviewReport", [null, { id: "", at }, { attemptId: "a", headSha: "h" }]],
  ["updateReviewReport", [null, { id: "z", at, content: null }, { attemptId: 7, headSha: "h" }]],
  ["reviewReportEntry", ["tests", { ci: ciRuns }]],
  ["reviewReportEntry", ["anatomia", { analysis: failing }]],
  ["reviewReportEntry", ["anatomia", { analysis: { domain: { targetDomains: [{ name: "a" }, {}] } } }]],
  ["reviewReportEntry", ["anatomia", {}]],
  ["reviewReportEntry", ["security", { security: { status: "passed" } }]],
  ["reviewReportEntry", ["review", { reviewer: "codex-sol", reviewerOutput: "ok" }]],
  ["finalReviewReportEntry", [{ conclusion: "success", reasons: [], reviewer: "claude-opus" }]],
  ["finalReviewReportEntry", [{ conclusion: "failure", reasons: ["r"], ci: ciRuns }]],
  ["finalReviewReportEntry", [null, { message: "boom" }]],
];

const native = new NativeSide();
let passed = 0;
const failures = [];

for (const [index, [name, callArgs]] of steps.entries()) {
  const outcomes = {};
  for (const [side, root] of Object.entries(sides)) {
    const filled = fill(callArgs, root);
    const outcome = side === "node" ? await nodeCall(name, filled) : await native.call(name, filled);
    outcome.records = takeRecords(root);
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
console.log(`review tools parity: ${passed}/${total} steps match`);
rmSync(work, { recursive: true, force: true });
process.exit(failures.length === 0 ? 0 : 1);
