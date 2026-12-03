import assert from "node:assert/strict";
import test from "node:test";
import { mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { classifyChange } from "../src/change-classification.mjs";
import {
  runPartialVerification,
  runReviewWithCapacityFallback,
} from "../src/runner.mjs";

function passingAnalysis(score, functions = 1) {
  return {
    domain: {
      hasTargetDomain: true,
      targetDomains: [{ name: "review-plan", changedAnchors: ["fn:changed"] }],
      unassignedAnchors: [],
    },
    quality: {
      changedFunctions: [{ anchor: "fn:changed" }],
      changedOrphans: [],
      complexity: { score, functions },
    },
    architecture: {
      verify: { pass: true, gates: [] },
      changedViolations: [],
    },
  };
}

test("the review executor is required explicitly", async () => {
  await assert.rejects(
    runReviewWithCapacityFallback({ reviewer: "codex-sol" }),
    /reviewer executor function is required/,
  );
});

test("capacity fallback executes the alternate reviewer", async () => {
  const reviewers = [];
  const result = await runReviewWithCapacityFallback({
    reviewer: "claude-opus",
    cwd: "E:/tmp/review",
    prompt: "review",
  }, async (options) => {
    reviewers.push(options.reviewer);
    return options.reviewer === "claude-opus"
      ? { ok: false, stdout: "usage limit", stderr: "" }
      : { ok: true, stdout: "ok", stderr: "" };
  });
  assert.deepEqual(reviewers, ["claude-opus", "codex-sol"]);
  assert.equal(result.ok, true);
  assert.equal(result.reviewer, "codex-sol");
});

test("moved-head verification replans and refreshes head-dependent evidence", async () => {
  const previousAnalysis = passingAnalysis(90);
  const calls = [];
  const testCases = [{
    name: "unit",
    command: "node",
    args: ["--test"],
    cwd: ".",
    timeoutMs: 60_000,
  }];
  const result = await runPartialVerification({
    request: {
      repository: "LUDIARS/Revisor",
      number: 266,
      headSha: "b".repeat(40),
      reviewMode: "verification",
      verificationTargets: ["anatomia"],
      testCases,
      previousReview: {
        reviewedHeadSha: "a".repeat(40),
        intentReviewCompleted: true,
        reviewer: "codex-sol",
        reviewPlan: {
          source: "advised",
          stages: [
            { id: "registered_tests", run: false },
            { id: "anatomia_code_analysis", run: false },
            { id: "security_review", run: false },
          ],
          testSelection: { selected: [], skipped: [] },
        },
        anatomia: { ...previousAnalysis, baselineComplexityScore: 90 },
        leakage: { totalFindings: 0 },
        ci: [{ name: "unit", status: "passed" }],
        security: { status: "passed", totalFindings: 0 },
        runtimeVerification: { score: 100, required: true, factors: [], evidence: [] },
      },
    },
    submitted: {
      classification: classifyChange({
        changedPaths: ["src/runner.mjs"],
        unifiedDiff: "",
      }),
    },
    settings: { costValidationModeEnabled: false },
    worktrees: { head: "head-worktree", base: "base-worktree", mergeBase: "merge-base" },
    anatomiaCliPath: "anatomia-cli",
    env: {},
    runSecurity: async () => {
      throw new Error("security is not a target in this fixture");
    },
    complexityDropThreshold: 10,
    analyze: async (options) => {
      calls.push(options);
      return passingAnalysis(options.cwd === "base-worktree" ? 70 : 75);
    },
  });

  assert.deepEqual(calls.map(({ cwd, base, includeProjectOrphans }) => ({
    cwd, base, includeProjectOrphans,
  })), [
    { cwd: "head-worktree", base: "merge-base", includeProjectOrphans: true },
    { cwd: "base-worktree", base: "HEAD", includeProjectOrphans: undefined },
  ]);
  assert.equal(result.plan.source, "deterministic");
  assert.deepEqual(result.plan.testSelection.selected, ["unit"]);
  assert.equal(result.baselineComplexityScore, 70);
  assert.equal(result.complexityScoreDelta, 5);
  assert.equal(result.runtimeVerification.required, false);
});

test("does not treat Anatomia's neutral score as a complexity baseline", async () => {
  const testCases = [{
    name: "unit",
    command: "node",
    args: ["--test"],
    cwd: ".",
    timeoutMs: 60_000,
  }];
  const result = await runPartialVerification({
    request: {
      repository: "LUDIARS/Vultus",
      number: 330,
      headSha: "b".repeat(40),
      reviewMode: "verification",
      verificationTargets: ["anatomia"],
      testCases,
      previousReview: {
        reviewedHeadSha: "a".repeat(40),
        intentReviewCompleted: true,
        reviewer: "codex-sol",
        reviewPlan: {
          source: "deterministic",
          stages: [],
          testSelection: { selected: [], skipped: [] },
        },
        anatomia: {
          ...passingAnalysis(100, 0),
          baselineComplexityScore: 100,
          baselineComplexityFunctionCount: 0,
        },
        leakage: { totalFindings: 0 },
        ci: [{ name: "unit", status: "passed" }],
        security: { status: "passed", totalFindings: 0 },
        runtimeVerification: { score: 100, required: false, factors: [], evidence: [] },
      },
    },
    submitted: {
      classification: classifyChange({
        changedPaths: ["server/src/index.ts"],
        unifiedDiff: "",
      }),
    },
    settings: { costValidationModeEnabled: false },
    worktrees: { head: "head-worktree", base: "base-worktree", mergeBase: "merge-base" },
    anatomiaCliPath: "anatomia-cli",
    env: {},
    runSecurity: async () => {
      throw new Error("security is not a target in this fixture");
    },
    complexityDropThreshold: 10,
    analyze: async ({ cwd }) => cwd === "base-worktree"
      ? passingAnalysis(100, 0)
      : passingAnalysis(77, 454),
  });

  assert.equal(result.baselineComplexityScore, 100);
  assert.equal(result.baselineComplexityFunctionCount, 0);
  assert.equal(result.complexityScoreDelta, null);
  assert.deepEqual(result.reasons, []);
});

test("does not compare against a persisted baseline without a function count", async () => {
  const result = await runPartialVerification({
    request: {
      repository: "LUDIARS/Revisor",
      number: 338,
      headSha: "b".repeat(40),
      reviewMode: "verification",
      verificationTargets: [],
      testCases: [],
      previousReview: {
        reviewedHeadSha: "a".repeat(40),
        intentReviewCompleted: true,
        reviewer: "codex-sol",
        anatomia: {
          ...passingAnalysis(85),
          baselineComplexityScore: 100,
        },
        leakage: { totalFindings: 0 },
        ci: [],
        security: { status: "passed", totalFindings: 0 },
        runtimeVerification: { score: 100, required: false, factors: [], evidence: [] },
      },
    },
    submitted: {
      classification: classifyChange({
        changedPaths: ["src/runner.mjs"],
        unifiedDiff: "",
      }),
    },
    settings: { costValidationModeEnabled: false },
    worktrees: { head: "head-worktree", base: "base-worktree", mergeBase: "merge-base" },
    anatomiaCliPath: "anatomia-cli",
    env: {},
    runSecurity: async () => {
      throw new Error("security is not a target in this fixture");
    },
    complexityDropThreshold: 10,
  });

  assert.equal(result.baselineComplexityScore, 100);
  assert.equal(result.baselineComplexityFunctionCount, null);
  assert.equal(result.complexityScoreDelta, null);
  assert.deepEqual(result.reasons, []);
});

function verificationFixture({
  ci,
  runTests = async () => ci,
  augurBlockTimeoutMs,
  autofixTests,
  commitAutofix,
  analyze,
  settings,
  runSecurity,
  env = {},
  readProfile,
  reusedStages = [],
}) {
  const testCases = [{ name: "unit", command: "node", args: ["--test"], cwd: ".", timeoutMs: 60_000 }];
  const classification = classifyChange({ changedPaths: ["server/src/index.ts"], unifiedDiff: "" });
  return runPartialVerification({
    request: {
      repository: "LUDIARS/Revisor",
      number: 926,
      headSha: "b".repeat(40),
      headRef: "feat/x",
      reviewMode: "verification",
      verificationTargets: ["tests"],
      reusedStages,
      testCases,
      augurBlockTimeoutMs,
      previousReview: {
        reviewedHeadSha: "a".repeat(40),
        intentReviewCompleted: true,
        reviewer: "codex-sol",
        reviewPlan: { source: "deterministic", stages: [], testSelection: { selected: [], skipped: [] } },
        anatomia: { ...passingAnalysis(90), baselineComplexityScore: 90 },
        leakage: { totalFindings: 0 },
        ci: [{ name: "unit", status: "passed" }],
        security: { status: "passed", totalFindings: 0 },
        runtimeVerification: { score: 100, required: false, factors: [], evidence: [] },
      },
    },
    submitted: { classification, unifiedDiff: "" },
    settings: settings ?? { costValidationModeEnabled: false },
    worktrees: { head: "head-worktree", base: "base-worktree", mergeBase: "merge-base" },
    anatomiaCliPath: null,
    env,
    runSecurity: runSecurity ?? (async () => ({ status: "passed", totalFindings: 0 })),
    complexityDropThreshold: 10,
    analyze: analyze ?? (async () => passingAnalysis(90)),
    runTests,
    runReview: async () => ({ ok: true, stdout: "", stderr: "" }),
    repoPath: "repo",
    autofixTests,
    commitAutofix,
    readProfile: readProfile ?? (async () => ({ classification, unifiedDiff: "+ fixed" })),
    resolveCli: async () => "anatomia-cli",
  });
}

test("verification mode repairs failing registered tests with the bounded autofix", async () => {
  const calls = [];
  const result = await verificationFixture({
    augurBlockTimeoutMs: 3_600_000,
    runTests: async ({ augurBlockTimeoutMs }) => {
      calls.push("tests");
      assert.equal(augurBlockTimeoutMs, 3_600_000);
      return [{ name: "unit", status: calls.includes("autofix") ? "passed" : "failed" }];
    },
    autofixTests: async ({ initialCi, runTests }) => {
      calls.push("autofix");
      assert.equal(initialCi[0].status, "failed");
      return { ci: await runTests({}), status: "passed", reviewer: "codex-sol" };
    },
    commitAutofix: async () => {
      calls.push("commit");
      return "c".repeat(40);
    },
    analyze: async ({ cliPath, cwd }) => {
      calls.push(`analyze:${cwd}`);
      return passingAnalysis(90);
    },
    reusedStages: ["anatomia", "review", "security"],
  });
  assert.deepEqual(calls.slice(0, 4), ["tests", "autofix", "tests", "commit"]);
  assert.ok(calls.includes("analyze:head-worktree"), "anatomia is re-run on the repaired head");
  assert.equal(result.reviewedHeadSha, "c".repeat(40));
  assert.match(result.contextSource, /^partial-verification-after-test-autofix:/);
  assert.equal(result.humanQuestion, null);
  assert.deepEqual(result.reasons, []);
  assert.deepEqual(result.reusedStages, ["review"]);
});

test("verification mode asks a human when the autofix cannot repair the tests", async () => {
  let committed = false;
  const result = await verificationFixture({
    ci: [{ name: "unit", status: "failed" }],
    autofixTests: async () => ({
      ci: [{ name: "unit", status: "failed" }],
      status: "exhausted",
      reviewer: "codex-sol",
    }),
    commitAutofix: async () => {
      committed = true;
      return "c".repeat(40);
    },
  });
  assert.equal(committed, false);
  assert.equal(result.reviewedHeadSha, "b".repeat(40));
  assert.match(result.humanQuestion, /自動テスト修正後も登録テストが失敗/);
  assert.ok(result.reasons.length > 0, "failed tests stay a blocking reason");
});

test("validation mode keeps the autofix model out of verification", async () => {
  let autofixCalled = false;
  const result = await verificationFixture({
    ci: [{ name: "unit", status: "failed" }],
    settings: { costValidationModeEnabled: true, costValidationSkipReview: true },
    autofixTests: async () => {
      autofixCalled = true;
      return { ci: [{ name: "unit", status: "passed" }], status: "passed", reviewer: "codex-sol" };
    },
    commitAutofix: async () => "c".repeat(40),
  });
  assert.equal(autofixCalled, false, "no review model runs while reviewer_autofix is skipped");
  assert.equal(result.reviewedHeadSha, "b".repeat(40));
  assert.match(result.contextSource, /^partial-verification:/);
  assert.ok(result.reasons.length > 0, "failed tests stay a blocking reason");
});

test("a repaired head re-runs the security scan instead of reusing the previous one", async () => {
  const scanned = [];
  const result = await verificationFixture({
    ci: [{ name: "unit", status: "failed" }],
    autofixTests: async () => ({
      ci: [{ name: "unit", status: "passed" }],
      status: "passed",
      reviewer: "codex-sol",
    }),
    commitAutofix: async () => "c".repeat(40),
    runSecurity: async () => {
      scanned.push("security");
      return { status: "passed", totalFindings: 0 };
    },
  });
  assert.deepEqual(scanned, ["security"], "the autofixed code is scanned, not the pre-fix code");
  assert.deepEqual(result.reasons, []);
});

test("a repaired head scans its final diff with the injected confidential-term configuration", async () => {
  const dir = mkdtempSync(join(tmpdir(), "terms-"));
  try {
    const termsPath = join(dir, "terms.json");
    writeFileSync(termsPath, JSON.stringify({ keywords: [
      { id: "product-001", value: "SecretTitle" },
    ] }));
    const classification = classifyChange({
      changedPaths: ["server/src/index.ts"],
      unifiedDiff: "+SecretTitle",
    });
    const result = await verificationFixture({
      ci: [{ name: "unit", status: "failed" }],
      env: { REVISOR_CONFIDENTIAL_TERMS_FILE: termsPath },
      autofixTests: async () => ({
        ci: [{ name: "unit", status: "passed" }],
        status: "passed",
        reviewer: "codex-sol",
      }),
      commitAutofix: async () => "c".repeat(40),
      readProfile: async () => ({
        classification,
        unifiedDiff: "+++ b/server/src/index.ts\n@@ -0,0 +1 @@\n+SecretTitle\n",
      }),
    });
    assert.ok(result.advisories.some((advisory) => advisory.includes("1 箇所 / 1 ファイル")));
    assert.equal(JSON.stringify(result.advisories).includes("SecretTitle"), false);
  } finally { rmSync(dir, { recursive: true, force: true }); }
});

test("an enforced confidential term becomes a blocking reason instead of an advisory", async () => {
  const dir = mkdtempSync(join(tmpdir(), "terms-"));
  try {
    const termsPath = join(dir, "terms.json");
    writeFileSync(termsPath, JSON.stringify({
      keywords: [{ id: "product-001", value: "SecretTitle" }],
      enforcement: { mode: "enforce-except", exceptRepositories: ["private-org/*"] },
    }));
    const classification = classifyChange({
      changedPaths: ["server/src/index.ts"],
      unifiedDiff: "+SecretTitle",
    });
    const result = await verificationFixture({
      ci: [{ name: "unit", status: "failed" }],
      env: { REVISOR_CONFIDENTIAL_TERMS_FILE: termsPath },
      autofixTests: async () => ({
        ci: [{ name: "unit", status: "passed" }],
        status: "passed",
        reviewer: "codex-sol",
      }),
      commitAutofix: async () => "c".repeat(40),
      readProfile: async () => ({
        classification,
        unifiedDiff: "+++ b/server/src/index.ts\n@@ -0,0 +1 @@\n+SecretTitle\n",
      }),
    });
    assert.ok(result.reasons.some((reason) => reason.includes("1 箇所 / 1 ファイル")));
    assert.equal(result.advisories.some((advisory) => advisory.includes("公開できない語")), false);
    assert.equal(JSON.stringify([result.reasons, result.advisories]).includes("SecretTitle"), false);
  } finally { rmSync(dir, { recursive: true, force: true }); }
});
