// Parity inputs for the decision logic (stage 1, second half): review plans, the merge gate,
// merge risk, the human-decision holds and the board's decision for each PR.
//
// The records are made up by a seeded generator in the shapes Revisor stores, with the
// fields sometimes missing, null or of an unexpected scalar type. No real PR data is used.

const STATUSES = ["open", "merged", "closed", "draft", undefined];
const CHECK_STATUSES = ["queued", "running", "test_ok", "action_required", "failed", "pending", undefined, null];
const KINDS = ["code", "infra", "config", "test", "docs", "asset", "generated", "other"];
const SURFACES = ["migration", "entrypoint", "ui", "infra", "cli", "worker"];
const STAGE_IDS = [
  "leakage_scan", "registered_tests", "anatomia_code_analysis", "anatomia_domain_review",
  "spec_requirements", "security_review", "reviewer_autofix", "genius_judgment", "unknown_stage",
];
const REASONS = [
  "Genius 判断カードには人間の判断が必要です",
  "対象ドメインが未設定です",
  "The head conflicts with the current 'main'; rebase the branch and submit a new review.",
  "The head conflicts with the current ''; rebase the branch and submit a new review.",
  "レビュアーが安全なドメイン／仕様定義に必要な情報が不足していると報告しました",
  "セキュリティスキャンが完了しませんでした: timeout",
  "セキュリティスキャンの結果を利用できません",
  "2 件の登録テストが失敗しました",
  "3 件の情報流出候補が残っています",
  "Anatomia ゲートが失敗しました: duplication",
  "",
  42,
  null,
];
const ERRORS = [
  "Anatomia could not start",
  "review investigation failed: ENOENT",
  "spawn claude ENOENT",
  "information leakage found",
  "registered test api failed",
  "2 security finding(s)",
  "reviewer timed out",
  "  the reviewer is unavailable  ",
  "provider not configured",
  "x is not a function",
  "could not resolve host",
  "plain failure",
  "",
  "   ",
  7,
  null,
];
const MERGE_ERRORS = [
  "pre-merge security scan did not complete",
  "Pre-Merge Security Scan produced no usable result",
  "merge conflict",
  "",
  null,
  3,
];
const ADVISORIES = [
  "複雑度スコアが 12 ポイント低下しました",
  "コールグラフ複雑度: 3",
  "複雑度比較は旧集計を使用: x",
  "1 件の変更関数が孤立しています",
  "Anatomia ゲートで所見があります: spec_linkage",
  "",
];
const GATES = ["spec_linkage", "coupling_delta", "convention_drift", "rule_conformance", "duplication", "custom_gate", undefined, null, 5];

function mulberry32(seed) {
  let state = seed >>> 0;
  return () => {
    state = (state + 0x6d2b79f5) >>> 0;
    let t = state;
    t = Math.imul(t ^ (t >>> 15), t | 1);
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

export function generator(seed) {
  const random = mulberry32(seed);
  const pick = (list) => list[Math.floor(random() * list.length)];
  const chance = (p) => random() < p;
  const int = (max) => Math.floor(random() * (max + 1));
  const some = (list, max) => Array.from({ length: int(max) }, () => pick(list));
  // Sets `key` to `value` most of the time; otherwise leaves it out or writes null.
  const maybe = (target, key, value, missing = 0.15) => {
    const roll = random();
    if (roll < missing) return target;
    if (roll < missing + 0.05) target[key] = null;
    else target[key] = value;
    return target;
  };
  return { random, pick, chance, int, some, maybe };
}

function classificationOf(g, base) {
  if (base && g.chance(0.6)) return base;
  const kinds = [...new Set(g.some(KINDS, 4))];
  const out = {
    kinds,
    counts: Object.fromEntries(kinds.map((kind) => [kind, g.int(9) + 1])),
    changedFiles: g.int(40),
    changedLines: g.pick([0, 1, 149, 150, 151, 450, 2999, g.int(5000)]),
    docsOnly: kinds.length > 0 && kinds.every((kind) => kind === "docs"),
    docsOrConfigOnly: kinds.every((kind) => kind === "docs" || kind === "config"),
    runtimeSurfaces: [...new Set(g.some(SURFACES, 3))],
  };
  g.maybe(out, "codeDomainRequired", g.pick([true, false, 0, "yes"]), 0.3);
  g.maybe(out, "dependencyOnly", g.pick([true, false, 1]), 0.4);
  g.maybe(out, "touchesSpec", g.chance(0.3), 0.4);
  g.maybe(out, "nativeSources", g.pick([true, false, "true"]), 0.5);
  return out;
}

function testCasesOf(g) {
  return Array.from({ length: g.int(5) }, (_, index) => {
    const testCase = { name: g.chance(0.1) ? `dup` : `case-${index}` };
    g.maybe(testCase, "runtime", g.pick([true, false, "true"]), 0.4);
    g.maybe(testCase, "always", g.pick([true, false, 1]), 0.6);
    g.maybe(testCase, "kinds", g.pick([[], [...new Set(g.some(KINDS, 3))], "code"]), 0.4);
    if (g.chance(0.05)) delete testCase.name;
    return testCase;
  });
}

function ciOf(g, testCases) {
  const names = [...testCases.map((testCase) => testCase.name), "other", "dup"];
  return Array.from({ length: g.int(5) }, () => {
    const entry = { name: g.pick(names), status: g.pick(["passed", "failed", "error", "skipped", "running", undefined]) };
    g.maybe(entry, "failed", g.pick([1, 3, 0, "2"]), 0.6);
    g.maybe(entry, "domain", g.pick(["core", "ui", "", "net"]), 0.5);
    if (entry.status === "skipped") {
      g.maybe(entry, "reason", g.chance(0.5) && typeof entry.domain === "string"
        ? `${entry.domain} に登録テストが無い` : "plan", 0.2);
    }
    g.maybe(entry, "advisory", g.pick(["flaky test", "slow suite", 4]), 0.7);
    return entry;
  });
}

function analysisOf(g) {
  const domain = {};
  g.maybe(domain, "hasTargetDomain", g.pick([true, false, 0, "x"]), 0.1);
  if (g.chance(0.7)) {
    domain.unassignedAnchors = g.chance(0.6) ? [] : ["a#f"];
    domain.targetDomains = Array.from({ length: g.int(2) }, () =>
      g.maybe({ id: "d" }, "changedAnchors", g.pick([[], ["x"], "ab", ""]), 0.3));
  }
  if (g.chance(0.3)) {
    domain.dualLayer = g.maybe({ unclassifiedAnchors: g.some(["a", "b"], 3) }, "wouldBlock", g.pick([true, false, 1]));
    g.maybe(domain.dualLayer, "mode", g.pick(["enforced", "advisory"]));
    g.maybe(domain.dualLayer, "blocking", g.pick([true, false]));
  }
  const quality = { changedOrphans: g.some(["o1", "o2"], 3) };
  if (g.chance(0.7)) quality.changedFunctions = g.some(["f"], 2);
  const violations = Array.from({ length: g.int(4) }, () => ({ rule: "r", severity: g.pick(["error", "warn", "info", undefined]) }));
  const architecture = { changedViolations: violations };
  if (g.chance(0.8)) {
    architecture.verify = g.chance(0.4)
      ? { pass: true }
      : g.maybe({ pass: g.pick([false, 0, null]) }, "gates",
        Array.from({ length: g.int(4) }, () => g.maybe({ gate: g.pick(GATES) }, "pass", g.pick([false, true, 0]))));
  } else if (g.chance(0.5)) architecture.verify = null;
  const analysis = { domain, quality, architecture };
  if (g.chance(0.25)) {
    analysis.spec = { dualLayer: g.maybe({ unownedClauses: g.some(["c"], 4), wouldBlock: true }, "mode", g.pick(["enforced", "x"])) };
    g.maybe(analysis.spec.dualLayer, "blocking", g.pick([true, false]));
  }
  return analysis;
}

function planOf(g, classification, testCases, review) {
  let plan = review.planReview({ classification, testCases });
  if (g.chance(0.5)) {
    plan = review.applyAdvisedPlan(plan, adviceOf(g, plan));
  }
  if (g.chance(0.2)) plan = review.applyCostValidationMode(plan, validationModeOf(g));
  return JSON.parse(JSON.stringify(plan));
}

function adviceOf(g, plan) {
  if (g.chance(0.08)) return g.pick([null, "skip", 5, []]);
  const names = [...plan.testSelection.selected, ...plan.testSelection.skipped.map((entry) => entry.name), "nope", 3];
  const advice = {
    stages: Array.from({ length: g.int(5) }, () => {
      const stage = { id: g.pick([...STAGE_IDS, 4]) };
      g.maybe(stage, "run", g.pick([true, false, "false"]), 0.1);
      g.maybe(stage, "reason", g.pick(["  依存だけ  ", "", "   ", "x".repeat(320), "理由"]), 0.4);
      return stage;
    }),
  };
  if (g.chance(0.6)) advice.testCases = g.some(names, 4);
  g.maybe(advice, "advisor", g.pick(["planner-a", 9]), 0.5);
  if (g.chance(0.05)) advice.stages.push(null);
  return advice;
}

function validationModeOf(g) {
  return g.pick([
    true, false, null, undefined, "on", [],
    { costValidationSkipReview: true },
    { costValidationSkipGenius: true, costValidationSkipAnatomiaDomain: "true" },
    { costValidationSkipReview: true, costValidationSkipGenius: true, costValidationSkipAnatomiaDomain: true },
  ]);
}

function pullRequestOf(g, index, modules, classification) {
  const pr = { id: `pr-${index}`, number: g.pick([index, 0, undefined, "12"]) };
  g.maybe(pr, "status", g.pick(STATUSES), 0.05);
  g.maybe(pr, "checkStatus", g.pick(CHECK_STATUSES), 0.05);
  g.maybe(pr, "reviewer", g.pick(["genius", "claude", ""]), 0.3);
  g.maybe(pr, "reasons", g.chance(0.2) ? [g.pick(REASONS)] : g.some(REASONS, 3), 0.15);
  g.maybe(pr, "error", g.pick(ERRORS), 0.5);
  g.maybe(pr, "mergeError", g.pick(MERGE_ERRORS), 0.7);
  g.maybe(pr, "humanQuestion", g.pick(["Which domain?", "", 0]), 0.7);
  g.maybe(pr, "headSha", g.pick(["aaa111", "bbb222"]), 0.1);
  g.maybe(pr, "reviewedHeadSha", g.pick(["aaa111", "ccc333"]), 0.5);
  g.maybe(pr, "createdAt", g.pick([
    "2026-12-01T09:00:00.000Z", "2026-12-02T09:00:00.000Z", "2026-12-02T09:00:00.000Z", "2026-11-30T23:59:59.999Z",
  ]), 0.1);
  g.maybe(pr, "updatedAt", g.pick(["2026-12-03T00:00:00.000Z", "2026-12-04T00:00:00.000Z"]), 0.2);
  if (g.chance(0.5)) pr.ci = ciOf(g, []);
  if (g.chance(0.3)) {
    pr.geniusGuidance = g.maybe({}, "cards", g.pick([[], [{ id: "c1" }], "cards"]), 0.2);
  }
  if (g.chance(0.4)) {
    pr.externalVerification = g.chance(0.1) ? null : {
      decision: g.pick(["accept", "reject", undefined]),
      source: g.pick(["ci-bot", undefined]),
      by: "verifier",
      at: "2026-12-05T00:00:00.000Z",
      headSha: g.pick(["aaa111", "bbb222", 7]),
    };
    if (pr.externalVerification) g.maybe(pr.externalVerification, "runId", g.pick(["run-1", 2]), 0.3);
  }
  if (g.chance(0.4)) pr.runtimeVerification = g.maybe({}, "required", g.pick([true, false, 1]), 0.1);
  if (g.chance(0.2)) pr.riskReassessment = g.maybe({}, "state", g.pick(["held", "failed", "reserved", "done"]), 0.1);
  if (g.chance(0.85)) {
    if (g.chance(0.1)) pr.mergeRisk = g.pick([null, 0, { score: "50" }, { score: Number.MAX_VALUE }, {}]);
    else {
      const runtimeVerification = modules["merge-risk"].assessRuntimeVerification({
        classification,
        testCases: testCasesOf(g),
        ci: pr.ci ?? [],
        reviewerOutput: g.chance(0.2) ? "REVISOR_NEEDS_RUNTIME_CHECK" : "",
        architectureErrorCount: g.int(2),
      });
      pr.mergeRisk = modules["merge-risk"].assessMergeRisk({
        classification,
        reasons: Array.isArray(pr.reasons) ? pr.reasons : [],
        advisories: g.some(ADVISORIES, 3),
        analysis: analysisOf(g),
        leakage: { totalFindings: g.pick([0, 0, 0, 2]) },
        ci: pr.ci ?? [],
        runtimeVerification,
        docsOnly: g.chance(0.2),
      });
    }
  }
  if (g.chance(0.15)) {
    // A passing review: what the board offers for automatic merge.
    Object.assign(pr, { status: "open", checkStatus: "test_ok", reasons: [], error: null, mergeError: null, humanQuestion: null });
    delete pr.riskReassessment;
    if (pr.mergeRisk && typeof pr.mergeRisk === "object" && g.chance(0.7)) {
      pr.mergeRisk = { ...pr.mergeRisk, score: g.pick([0, 12, 20, 44, 46, 99, 100]) };
    }
  }
  return pr;
}

function settingsOf(g) {
  if (g.chance(0.05)) return undefined;
  const settings = {};
  g.maybe(settings, "autoMergeEnabled", g.pick([true, true, true, false, 0, "", null]), 0.2);
  g.maybe(settings, "autoMergeRiskThreshold", g.pick([0, 20, 45, 100, 150, "30"]), 0.2);
  g.maybe(settings, "autoMergeRequiresRuntimeVerificationClear", g.pick([true, false]), 0.3);
  return settings;
}

/** The calls for the decision modules; `classifications` are classifyChange results of real patches. */
export function decisionCalls(modules, classifications, { seed = 20261214, count = 1500 } = {}) {
  const review = modules["review-plan"];
  const calls = [];
  const g = generator(seed);
  // Through JSON as eval receives them: a trailing undefined argument stays undefined (left
  // out), one in the middle becomes null on both sides.
  const push = (fn, args) => {
    const wire = [...args];
    while (wire.length > 0 && wire.at(-1) === undefined) wire.pop();
    calls.push({ fn, args: wire.map((arg) => (arg === undefined ? null : JSON.parse(JSON.stringify(arg)))) });
  };

  for (let index = 0; index < count; index += 1) {
    const classification = classificationOf(g, classifications.length > 0 ? g.pick(classifications) : null);
    const testCases = testCasesOf(g);
    const ci = ciOf(g, testCases);
    const analysis = analysisOf(g);
    const plan = planOf(g, classification, testCases, review);

    push("review-plan.planReview", [{ classification, testCases }]);
    push("review-plan.hasExecutableChange", [classification]);
    push("review-plan.applyAdvisedPlan", [review.planReview({ classification, testCases }), adviceOf(g, plan)]);
    push("review-plan.applyCostValidationMode", [plan, validationModeOf(g)]);
    push("review-plan.planVerification", [{
      classification, testCases, validationMode: validationModeOf(g),
      ...(g.chance(0.3) ? { validationModeEnabled: validationModeOf(g) } : {}),
    }]);
    push("review-plan.stageEnabled", [g.chance(0.1) ? null : plan, g.pick(STAGE_IDS)]);
    push("review-plan.codeAnalysisGating", [g.chance(0.1) ? g.pick([null, {}, { stages: [] }]) : plan]);
    push("review-plan.selectedTestCases", [g.chance(0.1) ? null : plan, testCases]);
    push("review-plan.skippedTestOutcomes", [g.chance(0.1) ? null : plan]);
    push("review-plan.reviewTier", [g.chance(0.2) ? g.pick([null, {}, { review: { tier: "doc_only" } }]) : plan]);
    push("review-plan.isMandatoryStage", [g.pick([...STAGE_IDS, null, 3])]);

    push("review-gate.hasAnalyzableChangedAnchors", [analysis]);
    push("review-gate.needsTargetDomain", [analysis, g.pick([true, false, undefined, 0]), g.pick([true, false, undefined, null]), g.pick([true, false, undefined])]);
    push("review-gate.dualLayerFindings", [analysis]);
    const security = g.pick([
      undefined, null,
      { status: "passed" },
      { status: "findings", totalFindings: g.int(4), failOnSeverity: g.pick(["high", "critical"]), reason: g.pick(["", "new deps", undefined]) },
      { status: "error", reason: g.pick(["timeout", undefined]) },
      { status: "skipped", reason: g.pick(["disabled by settings", "docs only", undefined]) },
      { status: "weird" },
      { status: undefined },
    ]);
    const gateInput = {
      finalAnalysis: analysis,
      complexityScoreDelta: g.pick([undefined, -12, -2.5, 0, 4, "−3", -0.1]),
      threshold: g.pick([5, 2, "3", 0]),
      reviewerOutput: g.pick(["", "PR_GATE_NEEDS_HUMAN: missing", "ok"]),
      leakage: { totalFindings: g.pick([0, 0, 1, 3, "2"]) },
      ci,
      plan: g.chance(0.15) ? null : plan,
      security,
    };
    for (const key of ["docsOnly", "docsOrConfigOnly", "codeDomainRequired", "domainReviewEnabled", "humanReviewRequired"]) {
      if (g.chance(0.35)) gateInput[key] = g.pick([true, false, null, 0, 1]);
    }
    push("review-gate.gateOutcome", [gateInput]);

    const runtimeInput = {
      classification,
      testCases,
      ci,
      reviewerOutput: g.pick(["", "please REVISOR_NEEDS_RUNTIME_CHECK", undefined, null, 5]),
      architectureErrorCount: g.pick([0, 1, 3, "2", undefined, null]),
    };
    push("merge-risk.assessRuntimeVerification", [runtimeInput]);
    const runtimeVerification = modules["merge-risk"].assessRuntimeVerification(runtimeInput);
    push("merge-risk.assessMergeRisk", [{
      classification,
      reasons: g.some(REASONS.filter((reason) => typeof reason === "string"), 2),
      advisories: g.some(ADVISORIES, 4),
      analysis: g.chance(0.1) ? null : analysis,
      leakage: g.pick([null, { totalFindings: 0 }, { totalFindings: 2 }]),
      ci,
      runtimeVerification: g.pick([runtimeVerification, undefined, { required: false, score: g.int(60) }]),
      plan: g.chance(0.2) ? null : plan,
      docsOnly: g.pick([false, true, undefined]),
    }]);
    push("merge-risk.riskBandOf", [g.pick([0, 20, 20.5, 45, 46, 75, 76, 100, -1, "30", null, undefined])]);

    const pr = pullRequestOf(g, index, modules, classification);
    push("external-verification.externalVerificationClears", [pr]);
    push("external-verification.externalVerificationDecision", [pr]);
    push("human-decision.hasConcreteReviewFailure", [pr]);
    push("human-decision.isSoleGeniusHumanDecisionHold", [pr]);
    push("human-decision.isHumanOverrideableReviewHold", [pr]);
    push("human-decision.canBypassPreMergeSystemFailure", [pr]);
    push("human-decision.approvedPullRequestForManualMerge", [pr]);
    push("merge-risk.effectiveMergeRisk", [pr]);
    const settings = settingsOf(g);
    push("pr-disposition.decidePullRequest", [pr, settings]);
    if (settings !== undefined) push("auto-merge.autoMergeDecision", [pr, settings]);
  }

  // Board ordering over batches of records, and the comparator itself.
  for (let batch = 0; batch < 60; batch += 1) {
    const pulls = Array.from({ length: 2 + g.int(12) }, (_, index) => {
      const pr = pullRequestOf(g, batch * 100 + index, modules, classificationOf(g, g.pick(classifications)));
      return pr;
    });
    const settings = settingsOf(g) ?? {};
    push("pr-disposition.decidePullRequests", [pulls, settings]);
    const decided = modules["pr-disposition"].decidePullRequests(pulls, settings);
    for (let index = 0; index + 1 < decided.length; index += 1) {
      push("pr-disposition.compareByBoardPriority", [decided[index], decided[index + 1]]);
      push("pr-disposition.compareByBoardPriority", [decided[index + 1], decided[index]]);
    }
  }

  // Hand-written holds that the generator reaches rarely.
  const hold = {
    status: "open", checkStatus: "action_required", reviewer: "genius", headSha: "aaa111",
    reasons: ["Genius 判断カードには人間の判断が必要です"], geniusGuidance: { cards: [{ id: "c" }] },
  };
  for (const pr of [
    hold,
    { ...hold, reviewedHeadSha: null },
    { ...hold, headSha: undefined },
    { ...hold, reasons: ["セキュリティスキャンの結果を利用できません"] },
    { status: "open", checkStatus: "failed", error: "  Anatomia could not load  ", reasons: [] },
    { status: "open", checkStatus: "failed", error: "Anatomia: registered test failed", reasons: [] },
    { status: "open", checkStatus: "failed", error: "spawn x ENOENT", reasons: ["セキュリティスキャンが完了しませんでした: a"] },
    { status: "open", checkStatus: "failed", error: "spawn x ENOENT", reasons: ["x"] },
    { status: "open", checkStatus: "action_required", reasons: [] },
    { status: "open", checkStatus: "action_required", ci: [null, { status: "failed" }] },
    { status: "open", mergeError: "PRE-MERGE SECURITY SCAN DID NOT COMPLETE" },
  ]) {
    for (const fn of [
      "human-decision.hasConcreteReviewFailure",
      "human-decision.isSoleGeniusHumanDecisionHold",
      "human-decision.isHumanOverrideableReviewHold",
      "human-decision.canBypassPreMergeSystemFailure",
      "human-decision.approvedPullRequestForManualMerge",
    ]) push(fn, [pr]);
  }
  for (const value of [undefined, null, "x", 5, []]) {
    push("human-decision.hasConcreteReviewFailure", [value]);
    push("human-decision.isHumanOverrideableReviewHold", [value]);
    push("external-verification.externalVerificationDecision", [value]);
    push("external-verification.externalVerificationClears", [value]);
  }
  return calls;
}
