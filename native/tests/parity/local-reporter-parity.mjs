#!/usr/bin/env node
// Stage 5d parity for what a review writes back to its local PR: LocalPrReporter
// (src/local-reporter.mjs), the lifecycle notice (src/pr-lifecycle-notice.mjs), the re-review scope
// (src/retry-review.mjs), the risk notice (src/risk-notice.mjs) and the risk reassessment cycle
// (src/risk-reassessment.mjs).
//
// The reporter runs over an in-memory scripted store on both sides; every store call and callback
// is recorded, and the clock moves one second on every call, so the order of its calls compares too.
//
//   node native/tests/parity/local-reporter-parity.mjs --bin <build>/revisor-native
import { spawn } from "node:child_process";
import { writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);

const reporterModule = await load("src/local-reporter.mjs");
const notice = await load("src/pr-lifecycle-notice.mjs");
const retry = await load("src/retry-review.mjs");
const riskNotice = await load("src/risk-notice.mjs");
const risk = await load("src/risk-reassessment.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
const show = process.env.PARITY_SHOW === "1";

const clone = (value) => (value === undefined ? undefined : JSON.parse(JSON.stringify(value)));

/** The Node twin of reporterSession in native/src/tools/reporter_calls.cpp. */
async function reporterSession(input) {
  const records = clone(input.records ?? {});
  const log = [];
  let ticks = 0;
  const now = () => new Date(Date.UTC(2026, 11, 1, 0, 0, ++ticks)).toISOString();
  const missing = (id) => new Error(`Local PR '${id}' was not found.`);
  const store = {
    getPullRequest: async (id) => {
      log.push({ op: "get", id });
      return Object.hasOwn(records, id) ? clone(records[id]) : null;
    },
    updatePullRequest: async (id, patch) => {
      log.push({ op: "update", id, patch: clone(patch) });
      if (!Object.hasOwn(records, id)) throw missing(id);
      records[id] = clone({ ...records[id], ...patch });
    },
    updatePullRequestWith: async (id, createPatch) => {
      if (!Object.hasOwn(records, id)) throw missing(id);
      const patch = await createPatch(clone(records[id]));
      log.push({ op: "updateWith", id, patch: clone(patch) });
      records[id] = clone({ ...records[id], ...patch });
      return clone(records[id]);
    },
  };
  if (input.events) store.appendPullRequestEvent = async (id, event) => { log.push({ op: "append", id, event: clone(event) }); };
  const callback = (mode, entry) => {
    log.push(clone(entry));
    if (mode === "throw") throw new Error("callback failed");
  };
  const options = input.options ?? {};
  const reporter = new reporterModule.LocalPrReporter(store, {
    afterCompleted: options.afterCompleted ? async (id) => callback(options.afterCompleted, { op: "afterCompleted", id }) : null,
    notifyCompletion: options.notifyCompletion
      ? async (pr) => callback(options.notifyCompletion, { op: "notifyCompletion", pullRequest: pr }) : null,
    notifyReviewStatus: options.notifyReviewStatus
      ? async (event, pr) => callback(options.notifyReviewStatus, { op: "notifyReviewStatus", event, pullRequest: pr }) : null,
    now,
  });
  const requeueMode = input.requeue ?? "record";
  const requeue = async (reserved) => callback(requeueMode, { op: "requeue", pullRequest: reserved });
  const notify = input.notify === undefined ? undefined : async (event, pr) => {
    log.push({ op: "notify", event, pullRequest: clone(pr) });
    if (input.notify === "throw") throw new Error("notify failed");
    return String(input.notify);
  };
  const results = [];
  for (const step of input.steps ?? []) {
    const [a0, a1] = step.args ?? [];
    try {
      let value;
      if (step.method === "notifyRiskOnce") await risk.notifyRiskOnce({ store, id: a0, event: String(a1), notify, now });
      else if (step.method === "handleRiskReassessment") {
        value = await risk.handleRiskReassessment({ store, id: a0, enabled: a1, requeue, notify, now });
      } else if (typeof reporter[step.method] === "function") await reporter[step.method](...(step.args ?? []));
      else throw new Error(`unknown step ${step.method}`);
      results.push(value === undefined ? {} : { value });
    } catch (error) {
      results.push({ error: { name: error?.name ?? "Error", message: error?.message ?? String(error) } });
    }
  }
  return { results, records: log, store: records };
}

async function notifyRiskSystem(input) {
  const calls = [];
  let index = 0;
  const transport = async (url, init) => {
    calls.push({ url, body: JSON.parse(init.body) });
    const answer = (input.answers ?? [])[index++];
    if (!answer || answer.fail) throw new Error("request failed");
    return {
      ok: answer.status >= 200 && answer.status <= 299,
      json: async () => JSON.parse(answer.body ?? ""),
    };
  };
  const result = await riskNotice.notifyRiskSystem({
    baseUrl: input.baseUrl, event: input.event, pullRequest: input.pullRequest, transport,
  });
  return { result, calls };
}

const nodeCalls = {
  pullRequestLifecycleMessage: notice.pullRequestLifecycleMessage,
  pullRequestLifecycleTone: notice.pullRequestLifecycleTone,
  failedVerificationTargets: retry.failedVerificationTargets,
  retryReviewScope: retry.retryReviewScope,
  conflictResolutionAfterReview: retry.conflictResolutionAfterReview,
  riskNoticeText: riskNotice.riskNoticeText,
  notifyRiskSystem,
  pendingReviewProjection: reporterModule.pendingReviewProjection,
  reporterSession,
};

async function nodeCall(name, callArgs) {
  try {
    const value = await nodeCalls[name](...callArgs);
    return value === undefined ? {} : { value: clone(value) };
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

// ---- fixtures ----

// Built at run time so the source carries no token-shaped literal.
const fakeToken = `ghp_${"A1b2C3d4E5".repeat(4).slice(0, 36)}`;
const HEAD = "a".repeat(40);
const OTHER = "b".repeat(40);
const basePr = {
  id: "lp-1",
  repository: "example/app",
  number: 12,
  title: "Add the export @everyone <@123>\nsecond line",
  headRef: "feature/export",
  baseRef: "main",
  status: "open",
  headSha: HEAD,
  jobId: "job-1",
};
const reasons = [
  "登録テスト npm test が失敗しました: /home/example/work/app/test/a.test.mjs (exit 1)",
  "情報流出: token " + fakeToken + " を検出",
  "Anatomia の複雑度が上がりました C:\\Users\\example\\repo\\src\\x.mjs",
  "セキュリティスキャン: http://localhost:3000/scan と http://192.168.1.2/a を確認",
  "レビュアーが差し戻しました src/foo.mjs https://example.com/a/b",
  "対象ドメイン外の変更 (=/opt/example/tool/bin/run)",
  "七つ目の理由",
];
const lifecycle = [
  ["created", basePr],
  ["created", { ...basePr, title: undefined }],
  ["review_passed", basePr],
  ["review_queued", basePr],
  ["review_failed", { ...basePr, reasons }],
  ["review_failed", { ...basePr, reasons: reasons.slice(0, 2) }],
  ["review_failed", { ...basePr, checkStatus: "failed", error: "git fetch failed: fatal: /srv/example/repos/app.git not found at http://10.0.0.5:8080/x" }],
  ["review_failed", { ...basePr, reasons: "not a list" }],
  ["review_failed", { ...basePr, reasons: [] }],
  ["merged", { ...basePr, mergeCommitSha: "0123456789abcdef0123", releaseTag: "v1.2.3", releaseUrl: "https://example.invalid/r/1" }],
  ["merged", basePr],
  ["closed", { ...basePr, closeReason: "Superseded by #13\n@here" }],
  ["closed", basePr],
  ["bypass_merged", { ...basePr, mergeCommitSha: "fedcba9876543210", bypassMerge: { reason: "Revisor down" } }],
  ["bypass_merged", { ...basePr, bypassMerge: "x" }],
  ["mystery", basePr],
  [undefined, basePr],
  ["created", { number: 3 }],
  ["created", null],
];

const stage = (headSha = HEAD) => ({ completed: true, headSha, at: "t0" });
const fullStages = { anatomia: stage(), tests: stage(), review: stage(), security: stage() };
const analysis = { domain: "export", quality: { score: 1 }, architecture: { layers: 2 } };
const reviewedPr = {
  ...basePr,
  reviewedHeadSha: HEAD,
  reviewStages: fullStages,
  anatomia: analysis,
  ci: [],
  security: { status: "passed" },
};
const retryCases = [
  [reviewedPr, HEAD],
  [reviewedPr, OTHER],
  [reviewedPr, OTHER, { reviewedContentUnchanged: true }],
  [{ ...reviewedPr, reasons: ["登録テスト vitest が失敗"] }, HEAD],
  [{ ...reviewedPr, reasons: ["レビュアーが差し戻しました"] }, HEAD],
  [{ ...reviewedPr, error: "opposite-model reviewer failed" }, HEAD],
  [{ ...reviewedPr, reviewPlan: { source: "advised" } }, HEAD],
  [{ ...reviewedPr, security: { status: "skipped" }, reasons: ["情報流出"] }, HEAD],
  [{ ...reviewedPr, mergeConflictAfterReview: { reviewedHeadSha: HEAD.toUpperCase() } }, OTHER],
  [{ ...reviewedPr, mergeConflictAfterReview: { reviewedHeadSha: OTHER } }, OTHER],
  [{ ...reviewedPr, reviewStages: { tests: stage() }, ci: [] }, HEAD],
  [{ ...reviewedPr, reviewStages: undefined, intentReviewCompleted: true }, HEAD],
  [{ ...reviewedPr, reviewStages: { ...fullStages, anatomia: stage(OTHER) } }, HEAD],
  [{ ...reviewedPr, anatomia: null }, HEAD],
  [null, HEAD],
  [reviewedPr, undefined],
];

const riskyPr = {
  ...basePr,
  checkStatus: "action_required",
  reasons: ["登録テストが失敗"],
  mergeRisk: {
    score: 120,
    band: "high",
    factors: [
      { code: "tests_failed", points: 60, detail: "登録テスト失敗" },
      { code: "large_change", points: 40 },
      { code: "runtime_verification", points: 20, detail: "動作確認なし" },
      { code: "extra", points: 1, detail: "4 つ目" },
    ],
  },
};

const job = (extra = {}, request = {}) => ({
  id: "job-1",
  request: { localPrId: "lp-1", headSha: HEAD, reviewMode: "full", ...request },
  ...extra,
});
const passedResult = {
  conclusion: "success",
  reviewedHeadSha: HEAD,
  reviewer: "claude-opus",
  analysis,
  baselineComplexityScore: 3,
  complexityScoreDelta: 1,
  analysisSource: "anatomia",
  anatomiaGate: { status: "passed", message: "Anatomia OK", reasons: "x", advisories: ["keep it small"], cliPath: "/secret" },
  ci: [{ name: "unit", status: "passed" }],
  leakage: { totalFindings: 0 },
  security: { status: "passed" },
  reasons: [],
  plan: { source: "default" },
  reviewerOutput: "looks fine",
  mergeRisk: { score: 10 },
};
const failedResult = {
  ...passedResult,
  conclusion: "failure",
  anatomiaGate: { status: "blocked", message: "Anatomia blocked" },
  reasons: ["レビュアーが差し戻しました"],
  humanQuestion: "Which export format?",
};

const session = (input) => ["reporterSession", [{ events: true, ...input }]];
const fullRun = (result, options, extraRequest = {}) => session({
  records: { "lp-1": { ...basePr, checkStatus: "open" } },
  options,
  steps: [
    { method: "queued", args: [job({}, { reviewLane: "fast", ...extraRequest })] },
    { method: "running", args: [job({}, extraRequest)] },
    { method: "reviewStageStarted", args: [{ localPrId: "lp-1", jobId: "job-1", stage: "anatomia", headSha: HEAD }] },
    { method: "reviewStageCompleted", args: [{ localPrId: "lp-1", jobId: "job-1", stage: "anatomia", headSha: HEAD, analysis, baselineComplexityScore: 2 }] },
    { method: "reviewStageStarted", args: [{ localPrId: "lp-1", jobId: "job-1", stage: "tests", headSha: HEAD.toUpperCase(), at: "2026-11-30T00:00:00.000Z" }] },
    { method: "reviewCiStarted", args: [{ localPrId: "lp-1", jobId: "job-1", headSha: HEAD, check: { name: "unit" } }] },
    { method: "reviewCiResult", args: [{ localPrId: "lp-1", jobId: "job-1", headSha: HEAD, check: { name: "unit", status: "passed", output: "ok" }, at: "2026-11-30T00:00:01.000Z" }] },
    { method: "reviewStageCompleted", args: [{ localPrId: "lp-1", jobId: "job-1", stage: "tests", headSha: HEAD, ci: [{ name: "unit", status: "passed" }] }] },
    { method: "reviewStageCompleted", args: [{ localPrId: "lp-1", jobId: "job-1", stage: "security", headSha: HEAD, security: { status: "skipped", reason: "設定で無効" } }] },
    { method: "reviewStageCompleted", args: [{ localPrId: "lp-1", jobId: "job-1", stage: "review", headSha: HEAD, reviewer: "claude-opus", plan: { source: "default" }, reviewerOutput: "fine" }] },
    { method: "completed", args: [job({ result }, extraRequest)] },
  ],
});

const steps = [
  ...lifecycle.map(([event, pr]) => ["pullRequestLifecycleMessage", [event, pr]]),
  ...["created", "review_passed", "review_queued", "review_failed", "merged", "closed", "bypass_merged", "other", null]
    .map((event) => ["pullRequestLifecycleTone", [event]]),
  ["failedVerificationTargets", [{ reasons }]],
  ["failedVerificationTargets", [{ reasons: ["登録テスト"], security: { status: "skipped" } }]],
  ["failedVerificationTargets", [{ error: "codex-security scan leaked a npm token" }]],
  ["failedVerificationTargets", [{ reasons: "登録テスト", error: null }]],
  ["failedVerificationTargets", [null]],
  ["conflictResolutionAfterReview", [{ reviewedHeadSha: HEAD, mergeConflictAfterReview: { reviewedHeadSha: HEAD.toUpperCase() } }]],
  ["conflictResolutionAfterReview", [{ reviewedHeadSha: 5, mergeConflictAfterReview: { reviewedHeadSha: HEAD } }]],
  ["conflictResolutionAfterReview", [{ mergeConflictAfterReview: { reviewedHeadSha: 1 } }]],
  ...retryCases.map((args) => ["retryReviewScope", args]),
  ["riskNoticeText", ["needs_human", riskyPr]],
  ["riskNoticeText", ["needs_human", { ...riskyPr, riskReassessment: { failure: "Could not be queued" }, reviewedHeadSha: "XYZ" + HEAD }]],
  ["riskNoticeText", ["merged", { ...riskyPr, mergeCommitSha: "abcdef0123456789" }]],
  ["riskNoticeText", ["needs_human", { ...basePr, mergeRisk: { score: "high" } }]],
  ["riskNoticeText", ["needs_human", { ...basePr, headSha: undefined, number: undefined }]],
  ["riskNoticeText", ["needs_human", { ...riskyPr, mergeRisk: { score: 101, factors: [null] } }]],
  ["notifyRiskSystem", [{ baseUrl: "", event: "needs_human", pullRequest: riskyPr }]],
  ["notifyRiskSystem", [{ baseUrl: "http://127.0.0.1:4000/", event: "needs_human", pullRequest: riskyPr, answers: [{ status: 200, body: '{"mention_admin_resolved":true}' }] }]],
  ["notifyRiskSystem", [{ baseUrl: "http://127.0.0.1:4000", event: "merged", pullRequest: { ...riskyPr, id: undefined }, answers: [{ status: 201, body: '{"mention_admin_resolved":"yes"}' }] }]],
  ["notifyRiskSystem", [{ baseUrl: "http://127.0.0.1:4000", event: "needs_human", pullRequest: riskyPr, answers: [{ status: 500, body: "{}" }] }]],
  ["notifyRiskSystem", [{ baseUrl: "http://127.0.0.1:4000", event: "needs_human", pullRequest: riskyPr, answers: [{ fail: true }] }]],
  ["notifyRiskSystem", [{ baseUrl: "http://127.0.0.1:4000", event: "needs_human", pullRequest: riskyPr, answers: [{ status: 200, body: "null" }] }]],
  ["notifyRiskSystem", [{ baseUrl: "http://127.0.0.1:4000", event: "needs_human", pullRequest: riskyPr, answers: [{ status: 200, body: "not json" }] }]],
  ["notifyRiskSystem", [{ baseUrl: "http://127.0.0.1:4000", event: "needs_human", pullRequest: riskyPr, answers: [{ status: 200, body: "3" }] }]],
  ["pendingReviewProjection", []],

  // A review from queue to a passed verdict, every callback recorded.
  fullRun(passedResult, { afterCompleted: "record", notifyCompletion: "record", notifyReviewStatus: "record" }),
  // A rejected review whose callbacks all throw: the verdict still lands.
  fullRun(failedResult, { afterCompleted: "throw", notifyCompletion: "throw", notifyReviewStatus: "throw" }),
  // A verification run that reuses stages, with no event log and no callbacks.
  { ...fullRun(passedResult, {}, { reviewMode: "verification", verificationTargets: ["tests", "security", "tests"], reusedStages: ["review", "anatomia"] }), noEvents: true },
  // A string of targets spreads into its characters, as JS does.
  fullRun({ conclusion: "success" }, {}, { verificationTargets: "ab" }),
  session({
    records: { "lp-1": { ...basePr } },
    options: { afterCompleted: "record", notifyCompletion: "record" },
    steps: [
      { method: "queued", args: [job({}, { reviewMode: "verification", verificationTargets: ["anatomia", "tests"] })] },
      { method: "running", args: [job({}, { reviewMode: "verification", verificationTargets: ["anatomia", "tests"] })] },
      { method: "reviewStageStarted", args: [{ localPrId: "lp-1", jobId: "job-1", stage: "anatomia", headSha: HEAD, at: "2026-11-30T00:00:02.000Z" }] },
      { method: "reviewCiStarted", args: [{ localPrId: "lp-1", jobId: "job-1", headSha: HEAD, check: {} }] },
      { method: "failed", args: [job({ error: "worker crashed" }, { reviewMode: "verification", verificationTargets: ["anatomia", "tests"] })] },
    ],
  }),
  session({
    records: { "lp-1": { ...basePr } },
    options: { afterCompleted: "record" },
    steps: [
      { method: "queued", args: [job({}, { riskReassessment: true })] },
      { method: "failed", args: [job({}, { riskReassessment: true })] },
    ],
  }),
  // A superseded job and a moved head write nothing.
  session({
    records: { "lp-1": { ...basePr, jobId: "job-2" } },
    options: { afterCompleted: "record" },
    steps: [
      { method: "running", args: [job()] },
      { method: "completed", args: [job({ result: passedResult })] },
      { method: "failed", args: [job({ error: "x" })] },
      { method: "reviewStageStarted", args: [{ localPrId: "lp-1", jobId: "job-1", stage: "tests", headSha: HEAD }] },
      { method: "reviewCiResult", args: [{ localPrId: "lp-1", jobId: "job-1", headSha: HEAD, check: { name: "unit" } }] },
      { method: "reviewStageCompleted", args: [{ localPrId: "lp-1", jobId: "job-1", stage: "tests", headSha: HEAD, ci: [] }] },
      { method: "reviewStageCompleted", args: [{ localPrId: "lp-1", jobId: "job-2", stage: "tests", headSha: OTHER, ci: [] }] },
      { method: "reviewStageStarted", args: [{ localPrId: "lp-9", jobId: "job-1", stage: "tests", headSha: HEAD }] },
      { method: "reviewStageStarted", args: [{ localPrId: "lp-1", jobId: "job-2", stage: "lint", headSha: HEAD }] },
      { method: "reviewStageCompleted", args: [{ localPrId: "lp-1", jobId: "job-2", stage: undefined, headSha: HEAD }] },
    ],
  }),
  // Older direct callers: no job id, no report yet.
  session({
    records: { "lp-1": { ...basePr, jobId: undefined } },
    steps: [
      { method: "reviewStageCompleted", args: [{ localPrId: "lp-1", stage: "security", headSha: HEAD, security: { status: "passed" } }] },
      { method: "reviewStageCompleted", args: [{ localPrId: "lp-1", stage: "review", headSha: HEAD, reviewer: "genius", antipatterns: [{ id: "AP-1" }] }] },
      { method: "reviewStageCompleted", args: [{ localPrId: "lp-1", stage: "anatomia", headSha: HEAD }] },
    ],
  }),
  session({
    records: { "lp-1": { ...basePr } },
    steps: [
      { method: "narrativeReconciled", args: ["lp-1", { headSha: HEAD.toUpperCase(), title: "Export orders as CSV", body: "## What\nCSV export" }] },
      { method: "narrativeReconciled", args: ["lp-1", { headSha: HEAD, title: null, body: "Only the body" }] },
      { method: "narrativeReconciled", args: ["lp-1", { headSha: HEAD, title: "", body: "x" }] },
      { method: "narrativeReconciled", args: ["lp-1", { headSha: HEAD, title: "T", body: "" }] },
      { method: "narrativeReconciled", args: ["lp-1", { headSha: OTHER, title: "T", body: "b" }] },
      { method: "narrativeReconciled", args: ["lp-1", { headSha: 7, title: "T", body: "b" }] },
      { method: "narrativeReconciled", args: ["lp-404", { headSha: HEAD, title: "T", body: "b" }] },
    ],
  }),
  session({
    records: { "lp-1": { ...basePr, title: undefined } },
    steps: [{ method: "narrativeReconciled", args: ["lp-1", { headSha: HEAD, title: "New", body: "b" }] }],
  }),

  // The risk reassessment cycle.
  session({
    records: { "lp-1": riskyPr },
    notify: "accepted",
    steps: [
      { method: "handleRiskReassessment", args: ["lp-1", true] },
      { method: "handleRiskReassessment", args: ["lp-1", true] },
    ],
  }),
  session({
    records: { "lp-1": riskyPr },
    notify: "accepted",
    requeue: "throw",
    steps: [
      { method: "handleRiskReassessment", args: ["lp-1", true] },
      { method: "handleRiskReassessment", args: ["lp-1", true] },
    ],
  }),
  session({
    records: { "lp-1": { ...riskyPr, humanQuestion: "Which format?" } },
    notify: "throw",
    steps: [{ method: "handleRiskReassessment", args: ["lp-1", true] }, { method: "handleRiskReassessment", args: ["lp-1", true] }],
  }),
  session({
    records: {
      "lp-1": { ...riskyPr, mergeRisk: { score: 40 } },
      "lp-2": riskyPr,
      "lp-3": { ...riskyPr, checkStatus: "running" },
      "lp-4": { ...riskyPr, checkStatus: "test_ok", mergeRisk: { score: 50 }, riskReassessment: { state: "completed" } },
      "lp-5": { ...riskyPr, riskReassessment: { state: "completed" } },
      "lp-6": { ...riskyPr, status: "merged" },
    },
    steps: [
      { method: "handleRiskReassessment", args: ["lp-1", true] },
      { method: "handleRiskReassessment", args: ["lp-2", false] },
      { method: "handleRiskReassessment", args: ["lp-3", true] },
      { method: "handleRiskReassessment", args: ["lp-4", true] },
      { method: "handleRiskReassessment", args: ["lp-5", true] },
      { method: "handleRiskReassessment", args: ["lp-6", true] },
      { method: "handleRiskReassessment", args: ["lp-404", true] },
    ],
  }),
  session({
    records: { "lp-1": { ...riskyPr, riskNotices: { merged: { status: "accepted", at: "t" } } } },
    notify: "mention_unconfirmed",
    steps: [
      { method: "notifyRiskOnce", args: ["lp-1", "needs_human"] },
      { method: "notifyRiskOnce", args: ["lp-1", "needs_human"] },
      { method: "notifyRiskOnce", args: ["lp-1", "merged"] },
    ],
  }),
  session({
    records: { "lp-1": riskyPr },
    steps: [{ method: "notifyRiskOnce", args: ["lp-1", "needs_human"] }, { method: "notifyRiskOnce", args: ["lp-404", "x"] }],
  }),
  // A reserved cycle finishes with the review it queued.
  session({
    records: { "lp-1": { ...riskyPr, jobId: "job-1", riskReassessment: { state: "reserved", originJobId: "job-0", attempts: 1 } } },
    options: { afterCompleted: "record" },
    steps: [{ method: "completed", args: [job({ result: { ...passedResult, reviewedHeadSha: undefined } }, { riskReassessment: true })] }],
  }),
  session({
    records: { "lp-1": { ...riskyPr, jobId: "job-1", riskReassessment: { state: "reserved", originJobId: "job-0" } } },
    options: { afterCompleted: "record" },
    steps: [{ method: "failed", args: [job({ error: "" }, { riskReassessment: true })] }],
  }),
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

const native = new NativeSide();
const failures = [];
const dumps = [];
let passed = 0;
for (const step of steps) {
  let [name, callArgs] = Array.isArray(step) ? step : step.call ?? [];
  if (!Array.isArray(step)) {
    // { ...session(...), noEvents } spreads the array's indices.
    name = step[0];
    callArgs = [{ ...step[1][0], events: !step.noEvents }];
  }
  const node = await nodeCall(name, clone(callArgs));
  const nat = await native.call(name, clone(callArgs));
  const label = `${name} ${JSON.stringify(callArgs).slice(0, 100)}`;
  if (show) console.log(`${label}\n  node:   ${JSON.stringify(node)}\n  native: ${JSON.stringify(nat)}`);
  if (JSON.stringify(node) === JSON.stringify(nat)) passed += 1;
  else {
    dumps.push({ name, args: callArgs, node, native: nat });
    failures.push(`${label}\n${diffPaths(node, nat).slice(0, 6).join("\n")}`);
  }
}
native.close();
for (const failure of failures) console.error(`FAIL ${failure}`);
if (process.env.PARITY_DUMP) writeFileSync(process.env.PARITY_DUMP, JSON.stringify(dumps, null, 1));
console.log(`local-reporter parity: ${passed}/${steps.length} steps match`);
process.exit(failures.length === 0 ? 0 : 1);
