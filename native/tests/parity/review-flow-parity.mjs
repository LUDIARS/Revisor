#!/usr/bin/env node
// Stage 5c parity for the review pipeline: the PR review runner (src/runner.mjs) and the helpers it
// drives (review-strategy, review-stage-progress, verification-test-domains, test-autofix,
// plan-advisor, pr-narrative, elegantia-antipatterns, concordia-context).
//
// The model, the registered tests, Anatomia, the security scan, Elegantia, Concordia's HTTP API and
// the Augur process are scripted fakes that answer from the same queues on both sides; Git (the
// worktrees, the change profile, the autofix commit and the branch advance) is real, on a fixture
// that is copied fresh for every runner case. Each step compares the answer and every call and event
// the fakes saw. Each side's root compares as <root>, a scratch suffix as <tmp>, a time as <iso>.
//
//   node native/tests/parity/review-flow-parity.mjs --bin <build>/revisor-native
import { spawn, spawnSync } from "node:child_process";
import { chmodSync, cpSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_") || name.startsWith("GIT_") || name.startsWith("LUDIARS_")) delete process.env[name];
}
const work = mkdtempSync(join(tmpdir(), "revisor-review-flow-parity-"));
Object.assign(process.env, {
  HOME: join(work, "home"),
  GIT_CONFIG_NOSYSTEM: "1",
  GIT_AUTHOR_NAME: "Example Author",
  GIT_AUTHOR_EMAIL: "author@example.invalid",
  GIT_COMMITTER_NAME: "Example Author",
  GIT_COMMITTER_EMAIL: "author@example.invalid",
  GIT_AUTHOR_DATE: "2026-12-01T00:00:00Z",
  GIT_COMMITTER_DATE: "2026-12-01T00:00:00Z",
  REVISOR_NODE_ROOT: repoRoot,
  REVISOR_NODE: process.execPath,
});
const imports = process.execArgv.flatMap((arg, i, all) => (arg === "--import" ? [all[i + 1]] : arg.startsWith("--import=") ? [arg.slice(9)] : []));
if (imports.length > 0) {
  process.env.NODE_OPTIONS = imports.map((spec) => `--import=${pathToFileURL(resolve(spec)).href}`).join(" ");
}
mkdirSync(process.env.HOME, { recursive: true });

const runner = await load("src/runner.mjs");
const strategy = await load("src/review-strategy.mjs");
const progress = await load("src/review-stage-progress.mjs");
const domains = await load("src/verification-test-domains.mjs");
const autofix = await load("src/test-autofix.mjs");
const advisor = await load("src/plan-advisor.mjs");
const narrative = await load("src/pr-narrative.mjs");
const elegantia = await load("src/elegantia-antipatterns.mjs");
const concordia = await load("src/concordia-context.mjs");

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

// ---- the fixture: a workspace root (Excubitor catalog, Anatomia folder) with repo and merge ----

const fixture = join(work, "fixture");
write(join(fixture, "Excubitor", "catalog", "services.yaml"),
  "services:\n  - code: concordia\n    port: 41001\n  - code: elegantia\n    port: 41002\n");
write(join(fixture, "Anatomia", "bin", "anatomia.mjs"), "// fake\n");
write(join(fixture, "Augur", "bin", "augur.mjs"), "// fake\n");
const repo = join(fixture, "repo");
mkdirSync(repo, { recursive: true });
sh(repo, "init", "-q", "-b", "main");
commit(repo, "initial", { "README.md": "# Example\n", "src/app.js": "export const a = 1;\n", "docs/guide.md": "guide\n" });
const heads = {};
const branch = (name, message, files) => {
  sh(repo, "checkout", "-q", "-b", name, "main");
  heads[name] = commit(repo, message, files);
  sh(repo, "checkout", "-q", "main");
};
branch("feature/code", "feat: code", { "src/app.js": "export const a = 2;\nexport const b = 3;\n" });
branch("feature/docs", "docs: guide", { "docs/guide.md": "guide v2\n" });
// A credential-shaped token, assembled here so this file carries none.
const fakeToken = ["AKIA", "EXAMPLE", "0".repeat(9)].join("");
branch("feature/leak", "feat: leak", { "src/config.js": `export const key = "${fakeToken}";\n` });
branch("feature/large", "feat: large", {
  "src/large.js": Array.from({ length: 1100 }, (_, i) => `export const v${i} = ${i};`).join("\n") + "\n",
});
const merge = join(fixture, "merge");
sh(fixture, "clone", "-q", "--no-local", repo, merge);
sh(fixture, "-C", repo, "remote", "add", "origin", merge);

// ---- analysis fixtures ----

const analysis = (names = ["core"], extra = {}) => ({
  project: { id: "example" },
  domain: {
    hasTargetDomain: names.length > 0,
    targetDomains: names.map((name) => ({ domain: { name }, anchors: [`src/${name}.js`] })),
    unassignedAnchors: [],
  },
  quality: {
    changedFunctions: [{ id: "src/app.js#a", complexity: 3 }],
    changedOrphans: [],
    complexity: { score: 12, functions: 2 },
    functionComplexity: { "src/app.js#a": 3 },
  },
  architecture: { verify: { pass: true, gates: [] }, changedViolations: [] },
  ...extra,
});
const initialAnalysis = { project: { id: "example" }, analysis: { files: 3, functions: 2, cacheHit: false } };
const passedTests = [{ name: "unit", status: "passed", output: "ok" }];
const failedTests = [{ name: "unit", status: "failed", output: "expected 2, got 3" }];
const defaults = {
  review: { result: { ok: true, code: 0, stdout: "looks right", stderr: "" } },
  tests: { result: passedTests },
  analyze: { result: analysis() },
  initialAnalyze: { result: initialAnalysis },
  security: { result: { status: "passed", findings: [], summary: "no findings" } },
  antipatterns: { result: { status: "fetched", items: [], skipped: 0, fetchedAt: "2026-12-01T00:00:00.000Z", reason: null, checkedAt: "2026-12-01T00:00:00.000Z" } },
  transport: { result: { status: 404, body: "" } },
  process: { result: { ok: true, code: 0, stdout: "{}", stderr: "" } },
  subjects: { result: ["feat: code"] },
};

// ---- the Node side's fakes (the same semantics as tools/review_flow_calls.cpp) ----

class Script {
  constructor(script = {}) {
    this.queues = script.queues ?? {};
    this.defaults = script.defaults ?? {};
    this.positions = {};
    this.records = [];
  }
  take(op) {
    const queue = this.queues[op];
    const index = this.positions[op] ?? 0;
    if (Array.isArray(queue) && index < queue.length) {
      this.positions[op] = index + 1;
      return queue[index];
    }
    return this.defaults[op] ?? {};
  }
  record(entry) { this.records.push(JSON.parse(JSON.stringify(entry))); }
  perform(op, options) {
    this.record({ op, options });
    return this.finish(this.take(op), options);
  }
  finish(item, options) {
    if (item.write && typeof item.write === "object") {
      const base = typeof options?.cwd === "string" && options.cwd ? options.cwd : options?.worktreePath ?? "";
      for (const [path, text] of Object.entries(item.write)) write(join(base, path), typeof text === "string" ? text : "");
    }
    if ("throw" in item) throw new Error(String(item.throw));
    return item.result === undefined ? undefined : JSON.parse(JSON.stringify(item.result));
  }
  transport() {
    return async (url, init = {}) => {
      this.record({ op: "transport", method: init.method ?? "GET", url: String(url) });
      const item = this.take("transport");
      if ("throw" in item) throw new Error(String(item.throw));
      const status = item.result?.status ?? 0;
      const body = item.result?.body ?? "";
      return { ok: status >= 200 && status < 300, status, json: async () => JSON.parse(body), text: async () => body };
    };
  }
  async tests(options) {
    const result = this.perform("tests", options);
    if (Array.isArray(result)) {
      for (const check of result) {
        await options.onCheckStarted?.(check);
        await options.onCheckResult?.(check);
      }
    }
    return result;
  }
}

async function scripted(script, body) {
  try {
    const result = await body();
    return { ...(result === undefined ? {} : { result }), records: script.records };
  } catch (error) {
    return { error: { name: error?.name ?? "Error", message: error?.message ?? String(error) }, records: script.records };
  }
}

function runnerFor(script, input) {
  const event = (name) => (payload) => script.record({ event: name, payload });
  const scheduleWork = input.script?.schedule
    ? async (work, { priority, reviewLane, onProgress }) => {
        script.record({ op: "schedule", work, options: { priority, reviewLane } });
        await onProgress({ type: "stage-start", at: "2026-01-01T00:00:00.000Z" });
        const options = work.options ?? {};
        if (work.stage === "registered_tests") {
          return script.tests({
            ...options,
            onCheckStarted: (check) => onProgress({ type: "ci-start", check, at: "2026-01-01T00:00:01.000Z" }),
            onCheckResult: (check) => onProgress({ type: "ci-result", check, at: "2026-01-01T00:00:02.000Z" }),
          });
        }
        const op = work.stage === "anatomia" ? "analyze"
          : work.stage === "anatomia_initial" ? "initialAnalyze"
          : work.stage === "reviewer" ? "review" : "security";
        return script.perform(op, options);
      }
    : null;
  return runner.createPrReviewRunner({
    cwd: input.cwd,
    env: input.env,
    ...(input.reviewerTimeoutMs === undefined ? {} : { reviewerTimeoutMs: input.reviewerTimeoutMs }),
    ...(input.complexityDropThreshold === undefined ? {} : { complexityDropThreshold: input.complexityDropThreshold }),
    runReview: async (options) => script.perform("review", options),
    runSecurity: async (options) => script.perform("security", options),
    runTests: (options) => script.tests(options),
    analyze: async (options) => script.perform("analyze", options),
    initialAnalyze: async (options) => script.perform("initialAnalyze", options),
    scheduleWork,
    mutateWorktrees: async (_path, fn) => fn(),
    transport: script.transport(),
    onReviewStageCompleted: event("onReviewStageCompleted"),
    onReviewStageStarted: event("onReviewStageStarted"),
    onReviewCiStarted: event("onReviewCiStarted"),
    onReviewCiResult: event("onReviewCiResult"),
    onNarrativeReconciled: event("onNarrativeReconciled"),
    fetchAntipatterns: async ({ cwd }) => script.perform("antipatterns", { cwd }),
  });
}

const nodeCalls = {
  codeChangedLines: (d) => strategy.codeChangedLines(d),
  editedDomainCount: (a) => strategy.editedDomainCount(a),
  assertMeaningfulReviewDiff: (p) => strategy.assertMeaningfulReviewDiff(p),
  selectReviewStrategy: (input) => strategy.selectReviewStrategy(input),
  investigationPrompt: (input) => strategy.investigationPrompt(input),
  REVIEW_STAGES: () => [...progress.REVIEW_STAGES],
  DETERMINISTIC_REVIEW_STAGES: () => [...progress.DETERMINISTIC_REVIEW_STAGES],
  securityStageCompleted: (s) => progress.securityStageCompleted(s),
  stageProgressRecord: (p) => progress.stageProgressRecord(p),
  reviewedHeadShaOf: (p) => progress.reviewedHeadShaOf(p),
  withCompletedStage: (...a) => progress.withCompletedStage(...a),
  stagePayloadPresent: (p, s) => progress.stagePayloadPresent(p, s),
  completedStagesForHead: (p, o) => [...progress.completedStagesForHead(p, o)],
  retainedStageProgress: (...a) => progress.retainedStageProgress(...a),
  retainedStageProjection: (...a) => progress.retainedStageProjection(...a),
  stageProgressFromResult: (...a) => progress.stageProgressFromResult(...a),
  verificationTestDomains: (c, p) => domains.verificationTestDomains(c, p),
  isTestAutofixEnabled: (p) => autofix.isTestAutofixEnabled(p),
  buildTestAutofixPrompt: (input) => autofix.buildTestAutofixPrompt(input),
  runTestAutofixLoop: (input) => {
    const script = new Script(input.script);
    return scripted(script, () => autofix.runTestAutofixLoop({
      initialCi: input.initialCi,
      ...(input.maxAttempts === undefined ? {} : { maxAttempts: input.maxAttempts }),
      repair: async ({ ci, attempt, maxAttempts }) => script.perform("repair", { ci, attempt, maxAttempts }),
      runTests: async () => script.perform("tests", {}),
    }));
  },
  PLAN_ADVISORS: () => [...advisor.PLAN_ADVISORS],
  resolveAugurCli: (folder) => advisor.resolveAugurCli(folder),
  advisorRequest: (input) => advisor.advisorRequest(input),
  parseAdvisorObjects: (t) => advisor.parseAdvisorObjects(t),
  parseAdvisorResponse: (t) => advisor.parseAdvisorResponse(t),
  advisePlan: ({ script: spec, ...input }) => {
    const script = new Script(spec);
    return scripted(script, () => advisor.advisePlan({
      ...input,
      runReview: async (options) => script.perform("review", options),
      execute: async (options) => script.perform("process", options),
    }));
  },
  narrativePrompt: (input) => narrative.narrativePrompt(input),
  sanitizeTitle: (v) => narrative.sanitizeTitle(v),
  sanitizeExplanation: (v) => narrative.sanitizeExplanation(v),
  parseNarrative: (t) => narrative.parseNarrative(t),
  applyNarrativeToBody: (b, o) => narrative.applyNarrativeToBody(b, o),
  reconcileNarrativeForReview: ({ script: spec, withCallback, ...input }) => {
    const script = new Script(spec);
    return scripted(script, () => narrative.reconcileNarrativeForReview({
      ...input,
      review: async (options) => script.perform("review", options),
      onReconciled: withCallback === "no" ? undefined : async (payload) => {
        script.record({ event: "onNarrativeReconciled", payload });
        const item = script.take("onReconciled");
        if ("throw" in item) throw new Error(String(item.throw));
      },
      loadCommitSubjects: async ({ cwd, mergeBase }) => script.perform("subjects", { cwd, mergeBase }),
    }));
  },
  normalizeAntipattern: (v) => elegantia.normalizeAntipattern(v),
  fetchElegantiaAntipatterns: (input) => {
    const script = new Script(input.script);
    const cache = new Map();
    const options = {
      cwd: input.cwd,
      fetchImpl: script.transport(),
      ...(input.baseUrl === undefined ? {} : { baseUrl: input.baseUrl }),
      ...(input.timeoutMs === undefined ? {} : { timeoutMs: input.timeoutMs }),
      cache,
      clock: () => input.now ?? 0,
    };
    return scripted(script, async () => {
      const first = await elegantia.fetchElegantiaAntipatterns(options);
      if (!input.twice) return first;
      return [first, await elegantia.fetchElegantiaAntipatterns(options)];
    });
  },
  optionalConcordiaUrl: (cwd, enabled) => concordia.optionalConcordiaUrl(cwd, enabled),
  loadConcordiaContext: (input) => {
    const script = new Script(input.script);
    return scripted(script, () => concordia.loadConcordiaContext({
      baseUrl: input.baseUrl, repository: input.repository, headRef: input.headRef, transport: script.transport(),
    }));
  },
  targetDomainQuestion: (r, n) => concordia.targetDomainQuestion(r, n),
  runReviewWithCapacityFallback: (options, { script: spec } = {}, fallback = {}) => {
    const script = new Script(spec);
    return scripted(script, () => runner.runReviewWithCapacityFallback(
      options, async (o) => script.perform("review", o), fallback,
    ));
  },
  runPrReview: (input) => {
    const script = new Script(input.script);
    return scripted(script, () => runnerFor(script, input)(input.request));
  },
};

async function nodeCall(name, callArgs) {
  try {
    const value = await nodeCalls[name](...callArgs);
    return value === undefined ? {} : { value: JSON.parse(JSON.stringify(value)) };
  } catch (error) {
    return { error: { name: error?.name ?? "Error", message: error?.message ?? String(error) } };
  }
}

class NativeSide {
  constructor() {
    this.child = spawn(bin, ["review-tools"], { stdio: ["pipe", "pipe", "inherit"] });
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

const ISO = /\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z/g;
function mask(value, root) {
  let text = JSON.stringify(value);
  if (root) text = text.replaceAll(root, "<root>");
  text = text.replace(/revisor-local-pr-[A-Za-z0-9]{6}/g, "revisor-local-pr-<tmp>").replace(ISO, "<iso>");
  const masked = JSON.parse(text);
  // Concurrent stages (Promise.all) may record in another order; the set of calls must match.
  const sortRecords = (node) => {
    if (node && typeof node === "object" && Array.isArray(node.records)) {
      node.records = node.records.map((r) => JSON.stringify(r)).sort().map((r) => JSON.parse(r));
    }
  };
  if (masked?.value) sortRecords(masked.value);
  return masked;
}

// ---- the steps ----

const ROOT = "<ROOT>";
const prBase = {
  repository: "example/app",
  headRepository: "example/app",
  number: 7,
  localPrId: "lp-7",
  jobId: "job-1",
  reviewRootPath: `${ROOT}/merge`,
  rootPath: `${ROOT}/repo`,
  baseRef: "main",
};
const pr = (headRef, extra = {}) => ({ ...prBase, headRef, headSha: heads[headRef], ...extra });
const settingsFor = (extra = {}) => ({
  version: 1,
  settings: {
    anatomiaFolder: `${ROOT}/Anatomia`,
    augurFolder: `${ROOT}/Augur`,
    reviewScratchRoot: `${ROOT}/scratch`,
    concordiaContextEnabled: false,
    ...extra,
  },
  secrets: {},
});
const run = (name, request, { settings = {}, queues = {}, schedule = false, ...rest } = {}) => ({
  runner: name,
  settings,
  input: {
    cwd: ROOT,
    env: { REVISOR_CONFIG_PATH: `${ROOT}/revisor.config.json`, PATH: process.env.PATH },
    request,
    script: { defaults, queues, schedule },
    ...rest,
  },
});
const advisedPlan = (stages = [{ id: "security_review", run: true, reason: "code" }]) => ({
  source: "deterministic",
  changeProfile: { kinds: ["code"], counts: { code: 1 }, changedFiles: 1, changedLines: 3, docsOnly: false, docsOrConfigOnly: false, codeDomainRequired: true },
  stages,
  testSelection: { selected: [{ name: "unit" }], skipped: [] },
});
const narrativeOut = JSON.stringify({ title: "feat: compute a and b", explanation: "Adds b next to a." });
const previousReview = {
  reviewer: "codex",
  anatomia: {
    domain: analysis().domain,
    quality: analysis().quality,
    architecture: analysis().architecture,
    baselineComplexityScore: 10,
    baselineComplexityFunctionCount: 2,
    baselineFunctionComplexity: { "src/app.js#a": 2 },
  },
  ci: passedTests,
  leakage: { totalFindings: 0, findings: [] },
  security: { status: "passed", findings: [] },
  reviewerOutput: "earlier review",
  intentReviewCompleted: true,
  runtimeVerification: { status: "verified" },
  antipatterns: null,
};

const diff = "diff --git a/src/app.js b/src/app.js\n--- a/src/app.js\n+++ b/src/app.js\n@@ -1 +1,2 @@\n-export const a = 1;\n+export const a = 2;\n+export const b = 3;\n";
const docsDiff = "diff --git a/docs/a.md b/docs/a.md\n--- a/docs/a.md\n+++ b/docs/a.md\n@@ -1 +1 @@\n-a\n+b\n";
const pullRequest = {
  title: "Compute b",
  body: "## 概要\nchange\n\n## 解説\nold\n\n## その他\nx\n",
  narrative: null,
  stageProgress: { headSha: "a".repeat(40), stages: { anatomia: { headSha: "a".repeat(40), at: "2026-12-01T00:00:00.000Z" } } },
  reviewedHeadSha: "A".repeat(40),
};

const steps = [
  // review-strategy
  ["codeChangedLines", [diff]],
  ["codeChangedLines", [docsDiff]],
  ["codeChangedLines", [null]],
  ["editedDomainCount", [analysis(["a", "b", "a"])]],
  ["editedDomainCount", [{ domain: { targetDomains: [{ domain: {} }, { domain: { name: "" } }] } }]],
  ["assertMeaningfulReviewDiff", [{ changedPaths: [], unifiedDiff: "" }]],
  ["assertMeaningfulReviewDiff", [{ changedPaths: ["a"], unifiedDiff: diff }]],
  ["selectReviewStrategy", [{ classification: { counts: { code: 1 }, codeDomainRequired: true }, unifiedDiff: diff, analysis: analysis(["a", "b", "c"]) }]],
  ["selectReviewStrategy", [{ classification: { counts: { code: 0 } }, unifiedDiff: docsDiff, analysis: analysis([]) }]],
  ["selectReviewStrategy", [{ classification: { codeDomainRequired: true }, unifiedDiff: diff, analysis: analysis(), settings: { largeReviewLineThreshold: 1 } }]],
  ["investigationPrompt", [{ request: pr("feature/code"), analysis: analysis(), unifiedDiff: diff }]],
  // review-stage-progress
  ["REVIEW_STAGES", []],
  ["DETERMINISTIC_REVIEW_STAGES", []],
  ["securityStageCompleted", [{ status: "passed" }]],
  ["securityStageCompleted", [{ status: "skipped" }]],
  ["securityStageCompleted", [null]],
  ["stageProgressRecord", [pullRequest]],
  ["reviewedHeadShaOf", [pullRequest]],
  ["reviewedHeadShaOf", [{}]],
  ["withCompletedStage", [pullRequest.stageProgress, "tests", "b".repeat(40), "2026-12-02T00:00:00.000Z"]],
  ["withCompletedStage", [null, "nope", "b".repeat(40)]],
  ["stagePayloadPresent", [{ anatomia: previousReview.anatomia }, "anatomia"]],
  ["completedStagesForHead", [pullRequest, { headSha: "a".repeat(40) }]],
  ["completedStagesForHead", [pullRequest, { headSha: "b".repeat(40), contentUnchanged: true }]],
  ["retainedStageProgress", [pullRequest, ["anatomia"], "c".repeat(40)]],
  ["retainedStageProjection", [{ ...pullRequest, ...previousReview }, ["anatomia", "tests", "review"]]],
  ["stageProgressFromResult", [{ ...previousReview, reusedStages: ["review"] }, "d".repeat(40), "2026-12-03T00:00:00.000Z"]],
  // verification-test-domains / test-autofix
  ["verificationTestDomains", [analysis(["a"]), analysis(["b"])]],
  ["verificationTestDomains", [null, null]],
  ["isTestAutofixEnabled", [{ stages: [{ id: "reviewer_autofix", enabled: true }] }]],
  ["isTestAutofixEnabled", [null]],
  ["buildTestAutofixPrompt", [{ request: pr("feature/code"), ci: failedTests, attempt: 1, maxAttempts: 3 }]],
  ["runTestAutofixLoop", [{ initialCi: failedTests, script: { queues: {
    repair: [{ result: { ok: true, changed: true, stdout: "fixed 1" } }, { result: { ok: true, changed: true, stdout: "fixed 2" } }],
    tests: [{ result: failedTests }, { result: passedTests }],
  } } }]],
  ["runTestAutofixLoop", [{ initialCi: failedTests, script: { queues: { repair: [{ result: { ok: true, changed: false, stdout: "nothing" } }] } } }]],
  ["runTestAutofixLoop", [{ initialCi: failedTests, script: { queues: { repair: [{ result: { ok: false, stdout: "secret" } }] } } }]],
  ["runTestAutofixLoop", [{ initialCi: failedTests, maxAttempts: 1, script: { queues: {
    repair: [{ result: { ok: true, changed: true } }], tests: [{ result: failedTests }],
  } } }]],
  ["runTestAutofixLoop", [{ initialCi: passedTests, script: {} }]],
  ["runTestAutofixLoop", [{ initialCi: failedTests, script: { queues: { repair: [{ throw: "repair broke" }] } } }]],
  // plan-advisor
  ["PLAN_ADVISORS", []],
  ["resolveAugurCli", [`${ROOT}/Augur`]],
  ["resolveAugurCli", [""]],
  ["advisorRequest", [{ request: pr("feature/code", { pullRequest }), plan: { stages: [] }, testCases: [{ name: "unit" }] }]],
  ["parseAdvisorObjects", ['noise {"a":1} {"b":{"c":"}"}} tail {']],
  ["parseAdvisorResponse", ['{"stages":[{"id":"security_review","enabled":false,"reason":"docs"}]}']],
  ["parseAdvisorResponse", ["not json"]],
  ["advisePlan", [{ advisor: "none", plan: { stages: [] }, script: {} }]],
  ["advisePlan", [{ advisor: "reviewer", plan: advisedPlan(), request: pr("feature/code"), testCases: [], cwd: ROOT, reviewer: "claude", leakageClear: false, script: {} }]],
  ["advisePlan", [{ advisor: "reviewer", plan: advisedPlan(), request: pr("feature/code"), testCases: [{ name: "unit" }], cwd: ROOT, reviewer: "claude", script: { queues: { review: [{ result: { ok: true, stdout: '{"stages":[{"id":"security_review","enabled":false,"reason":"docs only"}]}' } }] } } }]],
  ["advisePlan", [{ advisor: "reviewer", plan: advisedPlan([]), request: pr("feature/code"), testCases: [], cwd: ROOT, reviewer: "codex", script: { queues: { review: [{ result: { ok: false, stdout: "", stderr: "boom", code: 2 } }] } } }]],
  ["advisePlan", [{ advisor: "augur", plan: advisedPlan(), request: pr("feature/code"), testCases: [], cwd: ROOT, augurFolder: `${ROOT}/Augur`, script: { queues: { process: [{ result: { ok: true, code: 0, stdout: '{"stages":[]}', stderr: "" } }] } } }]],
  // pr-narrative
  ["narrativePrompt", [{ pullRequest, commitSubjects: ["feat: code"], diffText: diff }]],
  ["sanitizeTitle", ["  feat: x\nmore  "]],
  ["sanitizeTitle", [""]],
  ["sanitizeExplanation", ["## heading\ntext"]],
  ["parseNarrative", [`noise ${narrativeOut}`]],
  ["parseNarrative", ['{"title":7}']],
  ["applyNarrativeToBody", [pullRequest.body, { explanation: "new text", previousTitle: "Old" }]],
  ["applyNarrativeToBody", ["no section", { explanation: "x", previousTitle: null }]],
  ["reconcileNarrativeForReview", [{ request: pr("feature/code", { pullRequest }), diffText: diff, leakage: { totalFindings: 0 }, reviewer: "claude", cwd: ROOT, mergeBase: "abc", script: { queues: { review: [{ result: { ok: true, stdout: narrativeOut } }] } } }]],
  ["reconcileNarrativeForReview", [{ request: pr("feature/code", { pullRequest }), diffText: diff, leakage: { totalFindings: 1 }, reviewer: "claude", cwd: ROOT, mergeBase: "abc", script: {} }]],
  ["reconcileNarrativeForReview", [{ request: pr("feature/code", { pullRequest }), diffText: diff, leakage: { totalFindings: 0 }, reviewer: "claude", cwd: ROOT, mergeBase: "abc", withCallback: "no", script: {} }]],
  ["reconcileNarrativeForReview", [{ request: pr("feature/code", { pullRequest }), diffText: diff, leakage: { totalFindings: 0 }, reviewer: "claude", cwd: ROOT, mergeBase: "abc", script: { queues: { review: [{ result: { ok: true, stdout: narrativeOut } }], onReconciled: [{ throw: "store down" }] } } }]],
  // elegantia / concordia
  ["normalizeAntipattern", [{ id: "AP-1", title: "God object", detect: "x", fix: "y" }]],
  ["normalizeAntipattern", [{ id: 3 }]],
  ["fetchElegantiaAntipatterns", [{ cwd: ROOT, now: 1_800_000_000_000, twice: true, script: { queues: { transport: [{ result: { status: 200, body: JSON.stringify({ items: [{ id: "AP-1", title: "t", detect: "d", fix: "f" }, { bad: true }] }) } }] } } }]],
  ["fetchElegantiaAntipatterns", [{ cwd: ROOT, baseUrl: "http://127.0.0.1:9/", now: 0, script: { queues: { transport: [{ throw: "connect ECONNREFUSED" }] } } }]],
  ["fetchElegantiaAntipatterns", [{ cwd: "/", now: 0, script: {} }]],
  ["optionalConcordiaUrl", [ROOT, true]],
  ["optionalConcordiaUrl", [ROOT, false]],
  ["optionalConcordiaUrl", ["/", true]],
  ["loadConcordiaContext", [{ baseUrl: "http://127.0.0.1:41001/", repository: "https://github.com/Example/App.git", headRef: "feature/code", script: { queues: { transport: [{ result: { status: 200, body: JSON.stringify({ sessions: [
    { session: { id: "s1", provider: "codex", repo_origin: "git@github.com:example/app", branch: "main" }, conversation: [{ payload: { text: "hi" } }] },
    { session: { id: "s2", provider: "claude", repo_origin: "example/app", branch: "feature/code" }, conversation: [{ payload: { text: "branch work" } }] },
  ] }) } }] } } }]],
  ["loadConcordiaContext", [{ baseUrl: "http://127.0.0.1:41001", repository: "example/app", headRef: "x", script: { queues: { transport: [{ result: { status: 500, body: "" } }] } } }]],
  ["loadConcordiaContext", [{ baseUrl: null, repository: "example/app", headRef: "x", script: {} }]],
  ["targetDomainQuestion", ["example/app", 7]],
  // runner: capacity fallback
  ["runReviewWithCapacityFallback", [{ reviewer: "claude-opus", cwd: ROOT, prompt: "p" }, { script: { queues: { review: [{ result: { ok: false, stderr: "rate_limit (429)" } }, { result: { ok: true, stdout: "ok" } }] } } }, {}]],
  ["runReviewWithCapacityFallback", [{ reviewer: "claude-opus", cwd: ROOT, prompt: "p" }, { script: { queues: { review: [{ result: { ok: false, stderr: "usage limit" } }] } } }, { forcedModel: "codex" }]],
  ["runReviewWithCapacityFallback", [{ reviewer: "codex", cwd: ROOT, prompt: "p", purpose: "auxiliary" }, { script: { defaults } }, { forcedModel: "claude" }]],
  ["runReviewWithCapacityFallback", [{ reviewer: "codex", prompt: "p" }, { script: { queues: { review: [{ result: { ok: false, stderr: "bad flag" } }] } } }, {}]],
  ["runReviewWithCapacityFallback", [{ reviewer: "codex", prompt: "p", purpose: "auxiliary" }, { script: {} }, {}]],
  ["runReviewWithCapacityFallback", [{ reviewer: "codex-sol", prompt: "p" }, { script: {} }, {}]],
  ["runReviewWithCapacityFallback", [{ prompt: "p" }, { script: { queues: { review: [{ result: { ok: true, reviewer: "kept" } }] } } }, {}]],
  // the PR review runner
  run("happy path", pr("feature/code")),
  run("thin analysis fails closed", pr("feature/code"), { queues: { analyze: [{ result: { domain: { hasTargetDomain: true, targetDomains: [] }, quality: {}, architecture: {} } }] } }),
  run("docs only", pr("feature/docs")),
  run("schedule", pr("feature/code"), { schedule: true }),
  run("fork", { ...pr("feature/code"), headRepository: "fork/app" }),
  run("leak blocked", pr("feature/leak")),
  run("anatomia unavailable", pr("feature/code"), { queues: { analyze: [{ throw: "anatomia crashed" }] } }),
  run("anatomia gate off", pr("feature/code"), { settings: { anatomiaReviewGateEnabled: false } }),
  run("tests fail, validation mode", pr("feature/code"), { settings: { costValidationModeEnabled: true }, queues: { tests: [{ result: failedTests }] } }),
  run("tests fail, autofix repairs", pr("feature/code"), { queues: {
    tests: [{ result: failedTests }, { result: passedTests }],
    review: [{ result: { ok: true, stdout: "patched" }, write: { "src/fix.js": "export const fixed = true;\n" } }],
  } }),
  run("tests fail, autofix stalls", pr("feature/code"), { queues: { tests: [{ result: failedTests }] } }),
  run("tests fail, autofix model fails", pr("feature/code"), { queues: { tests: [{ result: failedTests }], review: [{ result: { ok: false, stderr: "crash" } }] } }),
  run("review fails", pr("feature/code"), { queues: { review: [{ result: { ok: false, code: 1, stdout: "", stderr: "fatal" } }] } }),
  run("review capacity fallback", pr("feature/code"), { queues: { review: [{ result: { ok: false, stderr: "429 rate limit" } }, { result: { ok: true, stdout: "fine" } }] } }),
  run("review edits and needs human", pr("feature/code"), { queues: {
    review: [{ result: { ok: true, stdout: "edited\nPR_GATE_NEEDS_HUMAN" }, write: { "docs/note.md": "note\n" } }],
  } }),
  run("final tests fail after review", pr("feature/code"), { queues: {
    review: [{ result: { ok: true, stdout: "edited" }, write: { "src/extra.js": "export const e = 1;\n" } }, { result: { ok: true, stdout: "no change" } }],
    tests: [{ result: passedTests }, { result: failedTests }],
  } }),
  run("large diff, multi-agent", pr("feature/large"), { queues: {
    review: [{ result: { ok: true, stdout: "investigated" } }, { result: { ok: true, stdout: "judged" } }],
  } }),
  run("investigation fails", pr("feature/large"), { queues: { review: [{ result: { ok: false, stderr: "investigation died" } }] } }),
  run("narrative reconciled", pr("feature/code", { pullRequest }), { queues: {
    review: [{ result: { ok: true, stdout: narrativeOut } }],
    subjects: [{ result: ["feat: code"] }],
  } }),
  run("concordia context", pr("feature/code"), { settings: { concordiaContextEnabled: true }, queues: {
    transport: [{ result: { status: 200, body: JSON.stringify({ sessions: [{ session: { id: "s1", provider: "codex", repo_origin: "example/app", branch: "feature/code" }, conversation: [{ payload: "x" }] }] }) } }],
  } }),
  run("reviewer advisor", pr("feature/code"), { settings: { planAdvisor: "reviewer" }, queues: {
    review: [{ result: { ok: true, stdout: '{"stages":[{"id":"security_review","enabled":false,"reason":"small"}]}' } }],
  } }),
  run("reviewer advisor with test cases", pr("feature/code", { testCases: [{ name: "unit", kinds: ["code"] }] }), { settings: { planAdvisor: "reviewer" }, queues: {
    review: [{ result: { ok: true, stdout: '{"stages":[{"id":"security_review","run":false,"reason":"small"}],"testCases":["unit"]}' } }],
  } }),
  run("risk reassessment", pr("feature/code", { riskReassessment: true }), { settings: { costValidationModeEnabled: true } }),
  run("verification: tests and leakage", pr("feature/code", { reviewMode: "verification", verificationTargets: ["tests", "leakage"], previousReview, reusedStages: ["review", "anatomia"] })),
  run("verification: anatomia and security", pr("feature/code", { reviewMode: "verification", verificationTargets: ["anatomia", "security"], previousReview, reusedStages: ["review"] })),
  run("verification: tests fail, autofix", pr("feature/code", { reviewMode: "verification", verificationTargets: ["tests"], previousReview, reusedStages: ["review", "anatomia"] }), { queues: {
    tests: [{ result: failedTests }, { result: passedTests }],
    review: [{ result: { ok: true, stdout: "fixed" }, write: { "src/fix.js": "export const f = 1;\n" } }],
  } }),
  run("verification: no previous analysis", pr("feature/code", { reviewMode: "verification", verificationTargets: ["tests"], previousReview: { ci: passedTests } })),
  run("verification: tests and anatomia fresh", pr("feature/code", { reviewMode: "verification", verificationTargets: ["tests", "anatomia"], previousReview: { ci: passedTests, leakage: { totalFindings: 0 } } })),
];

// ---- run ----

function diffPaths(a, b, path = "", out = []) {
  if (out.length > 8) return out;
  if (JSON.stringify(a) === JSON.stringify(b)) return out;
  if (a && b && typeof a === "object" && typeof b === "object" && Array.isArray(a) === Array.isArray(b)) {
    const keys = [...new Set([...Object.keys(a), ...Object.keys(b)])];
    for (const key of keys) diffPaths(a[key], b[key], `${path}.${key}`, out);
    return out;
  }
  const short = (v) => { const t = JSON.stringify(v); return t === undefined ? "undefined" : t.length > 300 ? `${t.slice(0, 300)}…` : t; };
  out.push(`  ${path}\n    node:   ${short(a)}\n    native: ${short(b)}`);
  return out;
}
const dumps = [];
const native = new NativeSide();
let passed = 0;
const failures = [];
let caseIndex = 0;
for (const step of steps) {
  let name;
  let callArgs;
  const outcomes = {};
  if (Array.isArray(step)) {
    [name, callArgs] = step;
    const root = join(work, "steps");
    rmSync(root, { recursive: true, force: true });
    cpSync(fixture, root, { recursive: true });
    const filled = JSON.parse(JSON.stringify(callArgs).replaceAll(ROOT, root));
    outcomes.node = mask(await nodeCall(name, filled), root);
    outcomes.native = mask(await native.call(name, filled), root);
  } else {
    caseIndex += 1;
    name = `runPrReview (${step.runner})`;
    for (const side of ["node", "native"]) {
      const root = join(work, "cases", String(caseIndex), side);
      rmSync(root, { recursive: true, force: true });
      cpSync(fixture, root, { recursive: true });
      const fill = (value) => JSON.parse(JSON.stringify(value).replaceAll(ROOT, root));
      writeFileSync(join(root, "revisor.config.json"), JSON.stringify(fill(settingsFor(step.settings))));
      const input = fill(step.input);
      const outcome = side === "node" ? await nodeCall("runPrReview", [input]) : await native.call("runPrReview", [input]);
      const branchHead = sh(join(root, "repo"), "rev-parse", step.input.request.headRef ?? "main");
      outcomes[side] = mask({ ...outcome, branchHead }, root);
    }
  }
  const node = JSON.stringify(outcomes.node);
  const nat = JSON.stringify(outcomes.native);
  if (show) console.log(`${name}\n  node:   ${node}\n  native: ${nat}`);
  if (node === nat) passed += 1;
  else {
    dumps.push({ name, node: outcomes.node, native: outcomes.native });
    failures.push(`${name}\n${diffPaths(outcomes.node, outcomes.native).slice(0, 6).join("\n")}`);
  }
}
native.close();
rmSync(work, { recursive: true, force: true });
for (const failure of failures) console.error(`FAIL ${failure}`);
if (process.env.PARITY_DUMP) writeFileSync(process.env.PARITY_DUMP, JSON.stringify(dumps, null, 1));
console.log(`review-flow parity: ${passed}/${steps.length} steps match`);
process.exit(failures.length === 0 ? 0 : 1);
