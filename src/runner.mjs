import { compareComplexity } from "./complexity-comparison.mjs";
import { reviewerFailureError } from "./reviewer-failure.mjs";
import { analyzePr, ensureInitialAnalysis, resolveAnatomiaCli } from "./anatomia.mjs";
import {
  evaluateAnatomiaReviewGate,
  runAnatomiaReviewGate,
} from "./anatomia-review-gate.mjs";
import { resolveWorkspaceRoot } from "./catalog.mjs";
import {
  loadConcordiaContext,
  loadPersistedConcordiaContext,
  optionalConcordiaUrl,
  targetDomainQuestion,
} from "./concordia-context.mjs";
import { readSettings } from "./config.mjs";
import { reconcileNarrativeForReview } from "./pr-narrative.mjs";
import { testsPassed } from "./ci.mjs";
import { runSecurePlannedTests as runPlannedTests } from "./praesidium-ci.mjs";
import { scanAddedDiffForLeaks } from "./leakage.mjs";
import { redactedReviewerOutput } from "./review-report.mjs";
import { configuredConfidentialTermsOutcome } from "./confidential-terms.mjs";
import { assessMergeRisk, assessRuntimeVerification } from "./merge-risk.mjs";
import { forcedReviewerFor } from "./forced-review-model.mjs";
import { advisePlan } from "./plan-advisor.mjs";
import { runSecurityScan, skippedSecurityScan } from "./security-scan.mjs";
import {
  alternateReviewer,
  reviewerCapacityUnavailable,
  reviewerForProvider,
  runReviewer,
} from "./reviewer.mjs";
import { buildReviewerPrompt } from "./reviewer-prompt.mjs";
import { fetchElegantiaAntipatterns } from "./elegantia-antipatterns.mjs";
import { antipatternReportBlock } from "./antipattern-review.mjs";
import {
  assertMeaningfulReviewDiff,
  investigationPrompt,
  selectReviewStrategy,
} from "./review-strategy.mjs";
import {
  buildTestAutofixPrompt,
  runTestAutofixLoop,
  isTestAutofixEnabled,
} from "./test-autofix.mjs";
import { gateOutcome, needsTargetDomain } from "./review-gate.mjs";
import { readChangeProfile } from "./review-diff.mjs";
import {
  codeAnalysisGating,
  applyCostValidationMode,
  planReview,
  planVerification,
  reviewTier,
  stageEnabled,
} from "./review-plan.mjs";
import {
  advanceLocalBranch,
  cleanupWorktrees,
  git,
  prepareLocalWorktrees,
} from "./workspace.mjs";
import { REVIEW_WORK_STAGES } from "./review-work.mjs";
import {
  reviewedHeadShaOf,
  securityStageCompleted,
} from "./review-stage-progress.mjs";
import { withWorktreeMutationLock } from "./worktree-mutation-lock.mjs";
import { verificationTestDomains } from "./verification-test-domains.mjs";

export async function commitAndAdvanceAutofix(cwd, repoPath, request) {
  const status = await git(cwd, ["status", "--porcelain"]);
  if (status) {
    await git(cwd, ["add", "--all"]);
    // `status --porcelain` が非空でも `add` の後に stage が空になることがある。
    // Windows の autocrlf がその典型で、 作業ツリー上は改行差で modified に見える
    // ファイルが index と同じ内容へ正規化され、 何も stage されないまま残る。
    // そこで commit すると「nothing to commit」で非ゼロ終了し、 審査全体が
    // 「git commit failed」で落ちる。 stage を一次情報として見る。
    if ((await git(cwd, ["diff", "--cached", "--name-only"])).trim()) {
      await git(cwd, [
        "-c",
        "user.name=LUDIARS Revisor",
        "-c",
        "user.email=revisor@localhost",
        "commit",
        "-m",
        "fix(pr-review): apply automated review fixes",
        "-m",
        "Revisor-Autofix: true",
      ]);
    }
  }
  const reviewedHead = await git(cwd, ["rev-parse", "HEAD"]);
  if (reviewedHead.toLowerCase() !== request.headSha.toLowerCase()) {
    await advanceLocalBranch(
      repoPath,
      request.headRef,
      request.headSha,
      reviewedHead,
    );
  }
  return reviewedHead;
}

function changeKindsDiffer(before, after) {
  const beforeKinds = before?.kinds ?? [];
  const afterKinds = after?.kinds ?? [];
  return beforeKinds.length !== afterKinds.length
    || beforeKinds.some((kind) => !afterKinds.includes(kind));
}

async function verifyAutofixPlan({ worktreePath, mergeBase, testCases, plan, targetDomains, augurFolder, anatomiaFolder, env, runTests = runPlannedTests }) {
  const ci = await runTests({ worktreePath, mergeBase, testCases, plan, targetDomains, augurFolder, anatomiaFolder, env });
  if (!testsPassed(ci)) {
    throw new Error(
      "Test autofix changed the review plan and the newly selected registered tests do not pass.",
    );
  }
  return ci;
}

async function worktreeChangeFingerprint(cwd) {
  const [diff, untracked] = await Promise.all([
    git(cwd, ["diff", "--binary", "HEAD", "--"]),
    git(cwd, ["ls-files", "--others", "--exclude-standard", "-z"]),
  ]);
  const paths = untracked.split("\0").filter(Boolean);
  const hashes = [];
  for (const path of paths) {
    hashes.push([path, await git(cwd, ["hash-object", "--", path])]);
  }
  return JSON.stringify({ diff, hashes });
}

async function autofixFailingTests({
  request,
  reviewer,
  forcedReviewModel = "",
  worktreePath,
  mergeBase,
  initialCi,
  testCases,
  plan,
  targetDomains,
  augurFolder,
  anatomiaFolder,
  env,
  runReview,
  runTests = runPlannedTests,
  reviewerTimeoutMs,
}) {
  let activeReviewer = reviewer;
  const outcome = await runTestAutofixLoop({
    initialCi,
    repair: async ({ ci, attempt, maxAttempts }) => {
      const before = await worktreeChangeFingerprint(worktreePath);
      const result = await runReviewWithCapacityFallback({
        reviewer: activeReviewer,
        cwd: worktreePath,
        prompt: buildTestAutofixPrompt({ request, ci, attempt, maxAttempts }),
        timeoutMs: reviewerTimeoutMs,
        // レビュー判断ではなく機械作業なので補助モデルで回す。
        purpose: "auxiliary",
        effort: "low",
      }, runReview, { forcedModel: forcedReviewModel });
      activeReviewer = result.reviewer;
      if (!result.ok) return { ...result, changed: false };
      const profile = await readChangeProfile(worktreePath, mergeBase);
      const leakage = scanAddedDiffForLeaks(profile.unifiedDiff);
      if (leakage.totalFindings > 0) {
        throw new Error(
          "Test autofix introduced potential information leakage; changes were discarded before commit or push.",
        );
      }
      const after = await worktreeChangeFingerprint(worktreePath);
      return { ...result, changed: before !== after };
    },
    runTests: () => runTests({
      worktreePath,
      mergeBase,
      testCases,
      plan,
      targetDomains,
      augurFolder,
      anatomiaFolder,
      env,
    }),
  });
  return { ...outcome, reviewer: activeReviewer };
}

function testAutofixHumanQuestion(status) {
  if (status === "model_failed") {
    return "自動テスト修正モデルが失敗しました。記録済みの登録テスト結果を確認してください";
  }
  if (status === "stalled") {
    return "自動テスト修正で進展がありません。失敗したテストまたは環境を確認してください";
  }
  return "制限回数の自動テスト修正後も登録テストが失敗しています";
}

export async function runReviewWithCapacityFallback(
  options,
  execute,
  { forcedModel = "" } = {},
) {
  if (typeof execute !== "function") {
    throw new TypeError("A reviewer executor function is required.");
  }
  // Auxiliary execution owns its bounded capacity fallback and never inherits
  // the review override. Do not repeat a two-provider attempt here.
  if (options.purpose === "auxiliary") {
    const result = await execute({ ...options, forcedModel: "", forcedEffort: "" });
    return { ...result, reviewer: result.reviewer ?? options.reviewer };
  }
  // A forced model pins the reviewer family too, so the reported reviewer
  // matches what actually ran instead of the one selection asked for.
  const forcedReviewer = forcedReviewerFor(forcedModel);
  const reviewer = forcedReviewer ?? options.reviewer;
  const first = await execute({ ...options, reviewer });
  if (first.ok || !reviewerCapacityUnavailable(first)) {
    return { ...first, reviewer };
  }
  // The capacity fallback exists to keep reviews moving by switching provider
  // family. While a model is forced that switch would silently review with the
  // model the operator excluded, so the capacity failure is surfaced instead.
  if (forcedReviewer) return { ...first, reviewer };
  const alternate = alternateReviewer(reviewer);
  const second = await execute({ ...options, reviewer: alternate });
  return { ...second, reviewer: alternate };
}

// The baseline analysis exists only to produce a complexity delta, and the
// project-wide initial analysis only to report what the repository looks like. A
// plan that drops code analysis drops both runs, which is where most of the saved
// time comes from.
async function analyzeCodeBaseline({
  cliPath,
  repoPath,
  repository,
  worktrees,
  enabled,
  analyze = analyzePr,
  initialAnalyze = ensureInitialAnalysis,
}) {
  if (!enabled) return { firstAnalysis: null, baseline: null };
  const [firstAnalysis, baseline] = await Promise.all([
    initialAnalyze({ cliPath, repoPath, repository }),
    analyze({ cliPath, cwd: worktrees.base, base: "HEAD" }),
  ]);
  return { firstAnalysis, baseline };
}

function buildGateResult({
  request,
  firstAnalysis,
  finalAnalysis,
  baseline,
  reviewer,
  contextSource,
  reviewedHeadSha,
  reviewerOutput = "",
  complexityDropThreshold,
  initialLeakage,
  leakage,
  ci,
  docsOnly = false,
  docsOrConfigOnly = docsOnly,
  plan,
  classification,
  security,
  humanReviewRequired = false,
  geniusGuidance = null,
  // Elegantia perspective block (antipatternReportBlock); informational, never a gate input.
  antipatterns = null,
  intentReviewCompleted = false,
  anatomiaGate = null,
  analysisSource = "anatomia-cli",
  additionalReasons = [],
  additionalAdvisories = [],
  // 公開できない語の検査に使う。 渡されなければ検査しない (既存の呼び出しを壊さない)。
  unifiedDiff = null,
  changedPaths = [],
  env = process.env,
}) {
  const complexityComparison = compareComplexity(baseline?.quality, finalAnalysis.quality);
  const complexityScoreDelta = complexityComparison.delta;
  // 件名・本文は squash commit の本文として公開面に出るので、差分と同じ検査にかける。
  const confidentialTerms = configuredConfidentialTermsOutcome({
    unifiedDiff,
    changedPaths,
    pullRequest: request?.pullRequest ?? null,
    repository: request?.repository ?? null,
    env,
  });
  const { reasons: gateReasons, advisories } = gateOutcome({
    finalAnalysis,
    complexityScoreDelta,
    threshold: complexityDropThreshold,
    reviewerOutput,
    leakage,
    ci,
    docsOnly,
    docsOrConfigOnly,
    codeDomainRequired: classification?.codeDomainRequired ?? true,
    domainReviewEnabled: stageEnabled(plan, "anatomia_domain_review"),
    plan,
    security,
    humanReviewRequired,
  });
  if (codeAnalysisGating(plan)) {
    advisories.push(complexityComparison.mode === "matched-functions"
      ? `コールグラフ複雑度: ${complexityComparison.compared} 件が対応、`
        + `${complexityComparison.added} 件を追加、${complexityComparison.removed} 件を削除; `
        + `新しい最大値 ${complexityComparison.addedMaximum}`
      : `複雑度比較は旧集計を使用: ${complexityComparison.reason}`);
  }
  const reasons = [...new Set([
    ...gateReasons,
    ...additionalReasons,
    ...(confidentialTerms.reason ? [confidentialTerms.reason] : []),
  ])];
  const runtimeVerification = assessRuntimeVerification({
    classification,
    testCases: request.testCases,
    ci,
    reviewerOutput,
    architectureErrorCount: codeAnalysisGating(plan)
      ? (finalAnalysis.architecture.changedViolations ?? [])
          .filter((violation) => violation.severity === "error").length
      : 0,
  });
  const mergeRisk = assessMergeRisk({
    classification,
    reasons,
    advisories,
    analysis: finalAnalysis,
    complexityScoreDelta,
    leakage,
    ci,
    runtimeVerification,
    plan,
    docsOnly,
  });
  return {
    conclusion: reasons.length === 0 ? "success" : "action_required",
    reviewMode: request.reviewMode,
    reviewer,
    // 判定に使ったレビュー本文そのもの。 通過した審査でも内容を読めるよう、秘匿行を伏せて残す。
    reviewerOutput: redactedReviewerOutput(reviewerOutput),
    intentReviewCompleted,
    contextSource,
    analysisSource,
    originalHeadSha: request.headSha,
    reviewedHeadSha,
    plan,
    initialAnalysis: firstAnalysis
      ? {
          project: firstAnalysis.project.id,
          files: firstAnalysis.analysis.files,
          functions: firstAnalysis.analysis.functions,
          cacheHit: firstAnalysis.analysis.cacheHit,
        }
      : null,
    analysis: finalAnalysis,
    baselineComplexityScore: baseline ? baseline.quality.complexity.score : null,
    baselineComplexityFunctionCount: baseline?.quality.complexity.functions ?? null,
    baselineFunctionComplexity: baseline?.quality.functionComplexity ?? null,
    complexityComparison,
    complexityScoreDelta,
    initialLeakage,
    leakage,
    ci,
    security,
    reasons,
    advisories: [
      ...advisories,
      ...additionalAdvisories,
      ...(anatomiaGate?.unavailable === true ? [anatomiaGate.message] : []),
      // 資格情報しか見ない leakage スキャンでは素通りする面。 enforcement 未宣言の
      // リポジトリでは見えるようにするだけ (詳細は confidential-terms.mjs)。
      ...(confidentialTerms.advisory ? [confidentialTerms.advisory] : []),
    ],
    runtimeVerification,
    mergeRisk,
    geniusGuidance,
    anatomiaGate,
    antipatterns,
  };
}

function buildAnatomiaBlockedResult({
  request,
  gate,
  complexityDropThreshold,
  initialLeakage,
  leakage = initialLeakage,
  ci = [],
  docsOnly,
  docsOrConfigOnly,
  plan,
  classification,
  reviewer = "skipped",
  contextSource = "anatomia-review-gate",
  unifiedDiff = null,
  changedPaths = [],
  env = process.env,
}) {
  return {
    ...buildGateResult({
      request,
      firstAnalysis: null,
      finalAnalysis: gate.analysis,
      baseline: null,
      reviewer,
      contextSource,
      reviewedHeadSha: request.headSha,
      unifiedDiff,
      changedPaths,
      env,
      complexityDropThreshold,
      initialLeakage,
      leakage,
      ci,
      docsOnly,
      docsOrConfigOnly,
      plan,
      classification,
      security: null,
      anatomiaGate: gate,
      additionalReasons: gate.reasons,
    }),
    humanQuestion: "LLM レビューを開始する前に Anatomia レビューゲート違反を解消してください",
  };
}

// The security scan runs once per review pass and once right before the squash
// merge — never after the reviewer autofix, which the pre-merge scan covers. It
// is skipped while the leakage gate or the registered tests already block, so no
// potentially leaking diff reaches the scanner and no scan cost is wasted.
//
// It is also skipped when the review plan dropped the vulnerability stage. That
// is the whole point of planning: a change with no executable content has no
// attack surface to scan, and paying a per-scan cost cap to be told so is the
// waste the plan exists to remove. The skip is recorded with its reason, so the
// gate reports it as an advisory rather than passing silently.
async function reviewSecurityScan({ runSecurity, worktrees, leakage, ci, settings, plan }) {
  if (!stageEnabled(plan, "security_review")) {
    return skippedSecurityScan("レビュー計画に不要なため");
  }
  if (leakage.totalFindings > 0) return skippedSecurityScan("情報流出検査でブロックされたため");
  if (!testsPassed(ci)) return skippedSecurityScan("登録テストが失敗したため");
  return runSecurity({
    worktreePath: worktrees.head,
    diffBase: worktrees.mergeBase,
    settings,
  });
}

function previousAnalysis(previousReview) {
  const anatomia = previousReview?.anatomia;
  if (!anatomia?.domain || !anatomia?.quality || !anatomia?.architecture) return null;
  return {
    domain: anatomia.domain,
    quality: anatomia.quality,
    architecture: anatomia.architecture,
  };
}

export async function runPartialVerification({
  request,
  submitted,
  settings,
  worktrees,
  anatomiaCliPath,
  env,
  runSecurity,
  complexityDropThreshold,
  analyze = analyzePr,
  runTests = runPlannedTests,
  // 再検証も途中で落ちる。 やり直した段階が通ったらその場で記録し、次の再投入では
  // それも飛ばせるようにする。
  checkpoint = () => Promise.resolve(),
  // テスト autofix に要る依存。 runReview が無ければ autofix は走らず従来どおり人間待ちになる。
  runReview = null,
  reviewerTimeoutMs,
  repoPath = null,
  commitAutofix = commitAndAdvanceAutofix,
  autofixTests = autofixFailingTests,
  readProfile = readChangeProfile,
  resolveCli = resolveAnatomiaCli,
}) {
  const previous = request.previousReview;
  const targets = new Set(request.verificationTargets ?? []);
  const executeTests = (options) => runTests({ ...options, augurBlockTimeoutMs: request.augurBlockTimeoutMs });
  // 載せ替えで SHA だけ変わったヘッドも同一内容として扱う。 判定は提出側が patch-id で
  // 行い、 request で渡ってくる (`local-pr-service.mjs`)。
  const previousReviewedHead = reviewedHeadShaOf(previous);
  const sameReviewedHead = request.reviewedContentUnchanged === true || (
    typeof previousReviewedHead === "string"
    && previousReviewedHead.toLowerCase() === request.headSha.toLowerCase()
  );
  // 再検証に入れたのは、モデルレビューを通過済みとして引き継いだから
  // (`retryReviewScope`)。 その前提をそのまま結果へ持ち越す。
  const reusedStages = Array.isArray(request.reusedStages) ? request.reusedStages : [];
  let analysis = targets.has("anatomia") ? null : previousAnalysis(previous);
  if (!targets.has("anatomia") && !analysis) {
    throw new Error("Partial verification requires the previous Anatomia result.");
  }
  // A review that failed before its Anatomia stage leaves no previous analysis
  // to select tests from. Analyse the head first then, and reuse that result
  // for the Anatomia stage below unless an autofix moves the head.
  const preAnalysis = targets.has("tests") && targets.has("anatomia") && !previousAnalysis(previous)
    ? await analyze({
        cliPath: anatomiaCliPath ?? await resolveCli(settings.anatomiaFolder),
        cwd: worktrees.head,
        base: worktrees.mergeBase,
        includeProjectOrphans: true,
      })
    : null;
  const testTargetDomains = targets.has("tests")
    ? verificationTestDomains(analysis ?? preAnalysis, previousAnalysis(previous))
    : [];
  let plan = planVerification({
    classification: submitted.classification,
    testCases: request.testCases,
    validationMode: settings,
  });
  let ci = targets.has("tests")
    ? await executeTests({
        worktreePath: worktrees.head,
        mergeBase: worktrees.mergeBase,
        testCases: request.testCases,
        plan,
        targetDomains: testTargetDomains,
        augurFolder: settings.augurFolder,
        anatomiaFolder: settings.anatomiaFolder,
        env,
      })
    : previous.ci;
  if (!Array.isArray(ci)) throw new Error("Partial verification requires the previous test result.");
  // 意図との一致は人間判断だが、 決定論的検査 (登録テスト) の失敗はどのみち LLM が直す
  // 修正なので、 モデルレビューを飛ばす verification でも有界 autofix は回す (neco 判断 2026-08-22)。
  // 修正が入った場合は head が進むので、 以降の leakage / anatomia / security は
  // 修正後の内容で取り直す。
  let reviewedHeadSha = request.headSha;
  let reviewer = previous.reviewer;
  let autofixApplied = false;
  let autofixStatus = null;
  // 検証モードは「レビューモデルを呼ばない」ことを約束する。 全体レビュー経路と同じく、
  // reviewer_autofix が skipped なら失敗した登録テストはそのまま blocking 証跡に残す。
  if (targets.has("tests")
      && !testsPassed(ci)
      && isTestAutofixEnabled(plan)
      && typeof runReview === "function") {
    const autofix = await autofixTests({
      request,
      reviewer: forcedReviewerFor(settings.forcedReviewModel) ?? previous.reviewer,
      worktreePath: worktrees.head,
      mergeBase: worktrees.mergeBase,
      initialCi: ci,
      testCases: request.testCases,
      plan,
      targetDomains: testTargetDomains,
      augurFolder: settings.augurFolder,
      anatomiaFolder: settings.anatomiaFolder,
      env,
      runReview,
      runTests: executeTests,
      reviewerTimeoutMs,
      forcedReviewModel: settings.forcedReviewModel,
    });
    reviewer = autofix.reviewer;
    ci = autofix.ci;
    autofixStatus = autofix.status;
    if (testsPassed(ci)) {
      const preAutofixClassification = submitted.classification;
      submitted = await readProfile(worktrees.head, worktrees.mergeBase);
      autofixApplied = true;
      // 修正で変更種別が動くと、 担当する登録テストの選定も変わる。 古い plan のまま
      // 「通った」と記録すると、 一度も走っていないテストが通ったことになる。
      if (changeKindsDiffer(preAutofixClassification, submitted.classification)) {
        plan = planVerification({
          classification: submitted.classification,
          testCases: request.testCases,
          validationMode: settings,
        });
        ci = await verifyAutofixPlan({
          worktreePath: worktrees.head,
          mergeBase: worktrees.mergeBase,
          testCases: request.testCases,
          plan,
          targetDomains: testTargetDomains,
          augurFolder: settings.augurFolder,
          anatomiaFolder: settings.anatomiaFolder,
          env,
          runTests: executeTests,
        });
      }
      if (repoPath) {
        reviewedHeadSha = await commitAutofix(worktrees.head, repoPath, request);
      }
    }
  }
  const autofixFailed = targets.has("tests") && !testsPassed(ci) && autofixStatus !== null;
  const leakage = targets.has("leakage") || autofixApplied
    ? scanAddedDiffForLeaks(submitted.unifiedDiff)
    : previous.leakage;
  if (!leakage) throw new Error("Partial verification requires the previous leakage result.");
  // 修正後の内容は前回の審査対象と別物なので、 引き継いだ決定論的証跡は使えない。
  // anatomia と security は取り直す (leakage は上で取り直し済み)。
  if (autofixApplied && !targets.has("anatomia")) {
    targets.add("anatomia");
    analysis = null;
  }
  if (autofixApplied) targets.add("security");
  if (targets.has("tests") && testsPassed(ci)) await checkpoint("tests", { ci });
  // 関数スナップショットは関数数と組でなければ検証できない (`complexity-comparison.mjs`
  // の `valid`)。 関数数を残していない古いチェックポイントを引き継いだ場合は、
  // 取りこぼしを検出できないので集計比較へ落ちる。 ゲートは緩まない。
  let baselineFunctionComplexity = previous.anatomia?.baselineFunctionComplexity ?? null;
  let baselineComplexity = typeof previous.anatomia?.baselineComplexityScore === "number"
    ? {
        score: previous.anatomia.baselineComplexityScore,
        ...(typeof previous.anatomia.baselineComplexityFunctionCount === "number"
          ? { functions: previous.anatomia.baselineComplexityFunctionCount }
          : {}),
      }
    : null;
  if (targets.has("anatomia")) {
    // autofix で anatomia が後から対象に入った場合、 呼び出し側は CLI を解決していない。
    const cliPath = anatomiaCliPath ?? await resolveCli(settings.anatomiaFolder);
    const [currentAnalysis, baseline] = await Promise.all([
      preAnalysis && !autofixApplied
        ? preAnalysis
        : analyze({
            cliPath,
            cwd: worktrees.head,
            base: worktrees.mergeBase,
            includeProjectOrphans: true,
          }),
      stageEnabled(plan, "anatomia_code_analysis")
        ? analyze({
            cliPath,
            cwd: worktrees.base,
            base: "HEAD",
          })
        : null,
    ]);
    analysis = currentAnalysis;
    baselineComplexity = baseline?.quality?.complexity ?? null;
    baselineFunctionComplexity = baseline?.quality?.functionComplexity ?? null;
    await checkpoint("anatomia", {
      analysis,
      baselineComplexityScore: baselineComplexity?.score ?? null,
      baselineComplexityFunctionCount: baselineComplexity?.functions ?? null,
      baselineFunctionComplexity,
      analysisSource: "anatomia-cli",
    });
  }
  if (!analysis) throw new Error("Partial verification requires an Anatomia result.");
  const security = targets.has("security")
    ? await reviewSecurityScan({
        runSecurity,
        worktrees,
        leakage,
        ci,
        settings,
        plan,
      })
    : previous.security;
  if (targets.has("security") && securityStageCompleted(security)) {
    await checkpoint("security", { security });
  }
  const actuallyReusedStages = reusedStages.filter((stage) => !targets.has(stage));
  const result = buildGateResult({
    request,
    firstAnalysis: null,
    finalAnalysis: analysis,
    baseline: baselineComplexity
      ? { quality: { complexity: baselineComplexity, functionComplexity: baselineFunctionComplexity } }
      : null,
    reviewer,
    unifiedDiff: submitted.unifiedDiff ?? null,
    changedPaths: submitted.changedPaths ?? [],
    env,
    contextSource: autofixApplied
      ? `partial-verification-after-test-autofix:${[...targets].join(",")}`
      : `partial-verification:${[...targets].join(",")}`,
    reviewedHeadSha,
    complexityDropThreshold,
    initialLeakage: leakage,
    leakage,
    ci,
    docsOnly: submitted.classification.docsOnly,
    docsOrConfigOnly: submitted.classification.docsOrConfigOnly,
    plan,
    classification: submitted.classification,
    security,
    intentReviewCompleted: actuallyReusedStages.includes("review")
      || previous.intentReviewCompleted === true,
    antipatterns: previous.antipatterns ?? null,
  });
  // autofix が入った head は審査時の内容と別物なので、 引き継ぎの前提が消える。
  const runtimeVerification = sameReviewedHead && !autofixApplied
    ? (previous.runtimeVerification ?? result.runtimeVerification)
    : result.runtimeVerification;
  const mergeRisk = assessMergeRisk({
    classification: submitted.classification,
    reasons: result.reasons,
    advisories: result.advisories,
    analysis,
    complexityScoreDelta: result.complexityScoreDelta,
    leakage,
    ci,
    runtimeVerification,
    plan,
    docsOnly: submitted.classification.docsOnly,
  });
  return {
    ...result,
    runtimeVerification,
    mergeRisk,
    // 飛ばした段階を判定と一緒に残す。 黙って飛ばすと、通っていない段階が通ったように
    // 見える事故になる。
    reusedStages: actuallyReusedStages,
    // モデルレビューを引き継いだ再検証は、判定の根拠になったそのレビューの本文も引き継ぐ。
    // 引き継いでいない再検証へ古い本文を残すと、今回の審査のレビューに見えてしまう。
    reviewerOutput: actuallyReusedStages.includes("review") || previous.intentReviewCompleted === true
      ? (previous.reviewerOutput ?? null)
      : null,
    humanQuestion: autofixFailed
      ? testAutofixHumanQuestion(autofixStatus)
      : needsTargetDomain(
          analysis,
          submitted.classification.docsOrConfigOnly,
          submitted.classification.codeDomainRequired,
          stageEnabled(plan, "anatomia_domain_review"),
        ) ? targetDomainQuestion(request.repository, request.number) : null,
  };
}

/**
 * Records a review-stage checkpoint. A failure here must not fail the review:
 * the checkpoint only saves work on a later run, and losing it costs one more
 * run of that stage. It is reported rather than swallowed so a permanently
 * broken checkpoint does not stay invisible.
 */
async function reportStageCompleted(report, checkpoint) {
  if (typeof report !== "function") return;
  try {
    await report(checkpoint);
  } catch (error) {
    const reason = error instanceof Error ? error.message : String(error);
    process.stderr.write(
      `Revisor could not record the '${checkpoint.stage}' review-stage checkpoint`
      + ` for ${checkpoint.localPrId}: ${reason}\n`,
    );
  }
}

/**
 * 段階チェックポイントの発行口。 request からの識別子を毎回書かずに済ませ、
 * 「その段階を通したときの head SHA」を取り違えないよう 1 箇所に閉じる。
 */
function stageCheckpointReporter(report, request) {
  return (stage, payload = {}) => reportStageCompleted(report, {
    localPrId: request.localPrId,
    jobId: request.jobId,
    stage,
    headSha: request.headSha,
    ...payload,
  });
}

export function createPrReviewRunner({
  cwd,
  env = process.env,
  reviewerTimeoutMs = 30 * 60_000,
  complexityDropThreshold = 10,
  runReview = runReviewer,
  runSecurity = runSecurityScan,
  runTests = runPlannedTests,
  analyze = analyzePr,
  initialAnalyze = ensureInitialAnalysis,
  scheduleWork = null,
  mutateWorktrees = withWorktreeMutationLock,
  transport = fetch,
  // Checkpoint for each review stage. Called the moment a stage passes so that a
  // crash later in the pipeline does not throw that work away; the requeued
  // review then runs only what is left (spec/feature/crash-recovery.md).
  onReviewStageCompleted = null,
  onReviewStageStarted = null,
  onReviewCiStarted = null,
  onReviewCiResult = null,
  onNarrativeReconciled = null,
  fetchAntipatterns = fetchElegantiaAntipatterns,
} = {}) {
  return async (request) => {
    if (request.repository !== request.headRepository) {
      throw new Error("Fork pull requests are not eligible for the local autofix review");
    }
    const configuredSettings = readSettings(env);
    // High-risk retries must execute the reviewer/autofix and all normal gates.
    const settings = request.riskReassessment === true
      ? { ...configuredSettings, costValidationModeEnabled: false, costValidationSkipReview: false,
          costValidationSkipGenius: false, costValidationSkipAnatomiaDomain: false }
      : configuredSettings;
    const workspaceRoot = resolveWorkspaceRoot(cwd);
    const repoPath = request.rootPath;
    const reportStage = stageCheckpointReporter(onReviewStageCompleted, request);
    // autofix が worktree を書き換えたら、そこから先の通過は request.headSha の
    // 内容が通ったことにならない。 チェックポイントはヘッドと worktree が一致して
    // いる間だけ書く — 通っていない内容が通ったように見える方が高くつく。
    let worktreeMatchesHead = true;
    const checkpoint = (stage, payload) =>
      (worktreeMatchesHead ? reportStage(stage, payload) : Promise.resolve());
    const worktrees = await mutateWorktrees(
      repoPath,
      () => prepareLocalWorktrees(request, settings),
    );
    try {
      const runStage = async (stage, options, priority) => {
        const reportStageName = stage === REVIEW_WORK_STAGES.INITIAL_ANALYZE ? "anatomia"
          : stage === REVIEW_WORK_STAGES.TEST ? "tests"
          : stage === REVIEW_WORK_STAGES.REVIEW ? "review" : stage;
        const onProgress = async (event) => {
          const report = event.type === "stage-start" ? onReviewStageStarted
            : event.type === "ci-start" ? onReviewCiStarted
            : event.type === "ci-result" ? onReviewCiResult : null;
          if (!report) return;
          await reportStageCompleted(report, { localPrId: request.localPrId, jobId: request.jobId,
            headSha: request.headSha, stage: reportStageName, check: event.check,
            at: event.at ?? new Date().toISOString() });
        };
        let result;
        if (!scheduleWork) {
          await onProgress({ type: "stage-start" });
          if (stage === REVIEW_WORK_STAGES.REVIEW) result = await runReview(options);
          else if (stage === REVIEW_WORK_STAGES.TEST) result = await runTests({ ...options,
            onCheckStarted: (check) => onProgress({ type: "ci-start", check }),
            onCheckResult: (check) => onProgress({ type: "ci-result", check }),
          });
          else if (stage === REVIEW_WORK_STAGES.ANALYZE) result = await analyze(options);
          else if (stage === REVIEW_WORK_STAGES.INITIAL_ANALYZE) result = await initialAnalyze(options);
          else if (stage === REVIEW_WORK_STAGES.SECURITY) result = await runSecurity(options);
          else throw new Error(`Unsupported review stage '${stage}'.`);
        } else {
          result = await scheduleWork({ stage, repository: request.repository, number: request.number,
            localPrId: request.localPrId, options }, { priority, reviewLane: request.reviewLane, onProgress });
        }
        return result;
      };
      // This binding is intentionally per PR. A pool task must always carry
      // the local PR identity that owns it, never an ambient mutable request.
      const executeReview = (options) => runStage(REVIEW_WORK_STAGES.REVIEW, options, 0);
      const runTestStage = (options) => runStage(REVIEW_WORK_STAGES.TEST, options, 1);
      const executeTests = (options) => runTestStage({ ...options, augurBlockTimeoutMs: request.augurBlockTimeoutMs });
      // Every PR analysis (baseline, front gate, final) goes through here, so the
      // dual-layer enforcement decision is made once from settings.
      const enforceDualLayerDomainGate = settings.anatomiaDualLayerGateMode === "enforced";
      const executeAnalysis = (options) =>
        runStage(REVIEW_WORK_STAGES.ANALYZE, {
          ...options,
          enforceDualLayerDomainGate,
          includeProjectOrphans: options.base !== "HEAD",
        }, 1);
      const executeInitialAnalysis = (options) =>
        runStage(REVIEW_WORK_STAGES.INITIAL_ANALYZE, options, 1);
      const executeSecurity = (options) => runStage(REVIEW_WORK_STAGES.SECURITY, options, 2);
      const reviewWithFallback = (options) =>
        runReviewWithCapacityFallback(options, executeReview, {
          forcedModel: settings.forcedReviewModel,
        });
      // The plan is decided from the submitted diff, before any expensive stage
      // runs, so the change profile is the first thing this review establishes.
      let submitted = await readChangeProfile(worktrees.head, worktrees.mergeBase);
      let docsOnly = submitted.classification.docsOnly;
      let docsOrConfigOnly = submitted.classification.docsOrConfigOnly;
      let codeDomainRequired = submitted.classification.codeDomainRequired;
      assertMeaningfulReviewDiff(submitted);
      if (request.reviewMode === "verification") {
        const partialAnatomiaCliPath = request.verificationTargets?.includes("anatomia")
          ? await resolveAnatomiaCli(settings.anatomiaFolder)
          : null;
        // Await inside the try block so finally cannot remove the disposable
        // worktrees while partial verification is still using them.
        return await runPartialVerification({
          request,
          submitted,
          settings,
          worktrees,
          anatomiaCliPath: partialAnatomiaCliPath,
          env,
          runSecurity: executeSecurity,
          complexityDropThreshold,
          analyze: executeAnalysis,
          runTests: runTestStage,
          checkpoint,
          runReview: executeReview,
          reviewerTimeoutMs,
          repoPath,
        });
      }
      let initialLeakage = scanAddedDiffForLeaks(submitted.unifiedDiff);
      const deterministicPlan = planReview({
        classification: submitted.classification,
        testCases: request.testCases,
      });
      const frontGatePlan = applyCostValidationMode(deterministicPlan, settings);
      // This is deliberately before plan advice and every reviewer invocation:
      // deterministic Anatomia violations must not consume an LLM review slot.
      let anatomiaGate = await runAnatomiaReviewGate({
        enabled: settings.anatomiaReviewGateEnabled,
        resolveCli: resolveAnatomiaCli,
        analyze: executeAnalysis,
        anatomiaFolder: settings.anatomiaFolder,
        cwd: worktrees.head,
        base: worktrees.mergeBase,
        plan: frontGatePlan,
        classification: submitted.classification,
      });
      if (anatomiaGate.status === "blocked") {
        return buildAnatomiaBlockedResult({
          request,
          gate: anatomiaGate,
          complexityDropThreshold,
          initialLeakage,
          docsOnly,
          docsOrConfigOnly,
          unifiedDiff: submitted.unifiedDiff,
          changedPaths: submitted.changedPaths,
          env,
          plan: frontGatePlan,
          classification: submitted.classification,
        });
      }
      // Narrative alignment is a review side effect, not a verdict. It runs only
      // after the mandatory local leakage and Anatomia front gates, and uses the
      // review-stage executor so it cannot bypass model capacity controls.
      await reconcileNarrativeForReview({
        request,
        diffText: submitted.unifiedDiff,
        leakage: initialLeakage,
        reviewer: settings.fallbackReviewer,
        cwd: worktrees.head,
        mergeBase: worktrees.mergeBase,
        enabled: settings.costValidationSkipReview !== true,
        review: executeReview,
        onReconciled: onNarrativeReconciled,
      });
      const concordiaUrl = optionalConcordiaUrl(cwd, settings.concordiaContextEnabled);
      const authorContext = await resolveAuthorContext({
        settings,
        concordiaUrl,
        request,
        workspaceRoot,
        env,
        transport,
      });
      // The forced model overrides author-based cross-check selection for review
      // judgments such as the plan advisor. Auxiliary narrative work is selected
      // independently by the review worker pool.
      let externalReviewer = forcedReviewerFor(settings.forcedReviewModel)
        ?? reviewerForProvider(
          authorContext?.provider,
          settings.fallbackReviewer,
          { oppositeModelReviewEnabled: settings.oppositeModelReviewEnabled === true },
        );
      let plan = await advisePlan({
        // The default is deterministic. An explicitly configured advisor is a
        // separate, visible model cost and remains subject to the plan floor.
        advisor: settings.costValidationSkipReview ? "none" : settings.planAdvisor,
        plan: deterministicPlan,
        request,
        testCases: request.testCases,
        cwd: worktrees.head,
        augurFolder: settings.augurFolder,
        anatomiaFolder: settings.anatomiaFolder,
        reviewer: externalReviewer,
        runReview: executeReview,
        leakageClear: initialLeakage.totalFindings === 0,
      });
      plan = applyCostValidationMode(plan, settings);
      codeDomainRequired = submitted.classification.codeDomainRequired
        && stageEnabled(plan, "anatomia_domain_review");
      const codeAnalysis = stageEnabled(plan, "anatomia_code_analysis");
      // An unavailable analysis is already a blocked gate (fail closed) and
      // returned above; this flag only guards the analysis stages that follow.
      const anatomiaUnavailable = anatomiaGate.unavailable === true;
      const anatomiaCliPath = anatomiaUnavailable
        ? null
        : (anatomiaGate.cliPath ?? await resolveAnatomiaCli(settings.anatomiaFolder));
      let [initial, { firstAnalysis, baseline }] = await Promise.all([
        anatomiaGate.analysis
          ? Promise.resolve(anatomiaGate.analysis)
          : executeAnalysis({
              cliPath: anatomiaCliPath,
              cwd: worktrees.head,
              base: worktrees.mergeBase,
            }),
        anatomiaUnavailable
          ? Promise.resolve({ firstAnalysis: null, baseline: null })
          : analyzeCodeBaseline({
              cliPath: anatomiaCliPath,
              repoPath,
              repository: request.repository,
              worktrees,
              enabled: codeAnalysis,
              analyze: executeAnalysis,
              initialAnalyze: executeInitialAnalysis,
            }),
      ]);
      if (!anatomiaUnavailable) {
        await checkpoint("anatomia", {
          analysis: initial,
          baselineComplexityScore: baseline ? baseline.quality.complexity.score : null,
          baselineComplexityFunctionCount: baseline?.quality.complexity.functions ?? null,
          baselineFunctionComplexity: baseline?.quality.functionComplexity ?? null,
          analysisSource: "anatomia-cli",
        });
      }
      let reviewStrategy = selectReviewStrategy({
        classification: submitted.classification,
        unifiedDiff: submitted.unifiedDiff,
        analysis: initial,
        settings,
      });
      plan = { ...plan, reviewStrategy };
      let initialCi = await executeTests({
        worktreePath: worktrees.head,
        mergeBase: worktrees.mergeBase,
        testCases: request.testCases,
        plan,
        targetDomains: initial.domain.targetDomains,
        headSha: request.headSha,
        augurFolder: settings.augurFolder,
        anatomiaFolder: settings.anatomiaFolder,
        env,
      });
      if (testsPassed(initialCi)) await checkpoint("tests", { ci: initialCi });
      let initialSecurity = await reviewSecurityScan({
        runSecurity: executeSecurity,
        worktrees,
        leakage: initialLeakage,
        ci: initialCi,
        settings,
        plan,
      });
      if (securityStageCompleted(initialSecurity)) {
        await checkpoint("security", { security: initialSecurity });
      }
      let gateInput = {
        request,
        firstAnalysis,
        baseline,
        complexityDropThreshold,
        initialLeakage,
        // 公開できない語の検査に使う。 ここへ置けば gateInput を spread する
        // 全経路が対象になる (途中で止まった審査結果にも所見が載る)。
        unifiedDiff: submitted.unifiedDiff,
        changedPaths: submitted.changedPaths,
        env,
        plan,
        classification: submitted.classification,
        security: initialSecurity,
        anatomiaGate,
        analysisSource: anatomiaUnavailable ? "anatomia-unavailable" : "anatomia-cli",
      };
      if (initialLeakage.totalFindings > 0) {
        return {
          ...buildGateResult({
            ...gateInput,
            finalAnalysis: initial,
            reviewer: null,
            contextSource: authorContext?.source ?? "leakage-blocked",
            reviewedHeadSha: request.headSha,
            leakage: initialLeakage,
            ci: initialCi,
            docsOnly,
            docsOrConfigOnly,
            security: initialSecurity,
          }),
          humanQuestion: "自動レビューを開始する前に情報流出候補を解消してください",
        };
      }
      if (!testsPassed(initialCi)) {
        // Validation mode promises that no review model is invoked. A failing
        // registered test remains blocking evidence instead of entering the
        // model-backed repair loop.
        if (!isTestAutofixEnabled(plan)) {
          return {
            ...buildGateResult({
              ...gateInput,
              finalAnalysis: initial,
              reviewer: "skipped",
              contextSource: "cost-validation-mode",
              reviewedHeadSha: request.headSha,
              leakage: initialLeakage,
              ci: initialCi,
              docsOnly,
              docsOrConfigOnly,
              security: initialSecurity,
              intentReviewCompleted: true,
            }),
            humanQuestion: "検証を続行する前に登録テストを成功させてください",
          };
        }
        // ここから worktree は request.headSha の内容ではなくなる。 以降の通過を
        // このヘッドの通過として記録しない。
        worktreeMatchesHead = false;
        const autofix = await autofixFailingTests({
          request,
          reviewer: externalReviewer,
          worktreePath: worktrees.head,
          mergeBase: worktrees.mergeBase,
          initialCi,
          testCases: request.testCases,
          plan,
          targetDomains: initial.domain.targetDomains,
          augurFolder: settings.augurFolder,
          anatomiaFolder: settings.anatomiaFolder,
          env,
          runReview: executeReview,
          runTests: executeTests,
          reviewerTimeoutMs,
          forcedReviewModel: settings.forcedReviewModel,
        });
        externalReviewer = autofix.reviewer;
        initialCi = autofix.ci;
        if (!testsPassed(initialCi)) {
          return {
            ...buildGateResult({
              ...gateInput,
              finalAnalysis: initial,
              reviewer: externalReviewer,
              contextSource: "registered-test-autofix",
              reviewedHeadSha: request.headSha,
              leakage: initialLeakage,
              ci: initialCi,
              docsOnly,
              docsOrConfigOnly,
              security: initialSecurity,
            }),
            humanQuestion: testAutofixHumanQuestion(autofix.status),
          };
        }
        // Test repair happens before the single intent review. Refresh the
        // deterministic evidence now; no reviewer has run yet.
        const preAutofixClassification = submitted.classification;
        submitted = await readChangeProfile(worktrees.head, worktrees.mergeBase);
        docsOnly = submitted.classification.docsOnly;
        docsOrConfigOnly = submitted.classification.docsOrConfigOnly;
        const reviewPlanChanged = changeKindsDiffer(
          preAutofixClassification,
          submitted.classification,
        );
        if (reviewPlanChanged) {
          plan = applyCostValidationMode(planReview({
            classification: submitted.classification,
            testCases: request.testCases,
          }), settings);
          initialCi = await verifyAutofixPlan({
            worktreePath: worktrees.head,
            mergeBase: worktrees.mergeBase,
            testCases: request.testCases,
            plan,
            targetDomains: initial.domain.targetDomains,
            augurFolder: settings.augurFolder,
            anatomiaFolder: settings.anatomiaFolder,
            env,
            runTests: executeTests,
          });
        }
        codeDomainRequired = submitted.classification.codeDomainRequired
          && stageEnabled(plan, "anatomia_domain_review");
        initialLeakage = scanAddedDiffForLeaks(submitted.unifiedDiff);
        if (!anatomiaUnavailable) {
          initial = await executeAnalysis({
            cliPath: anatomiaCliPath,
            cwd: worktrees.head,
            base: worktrees.mergeBase,
          });
          if (settings.anatomiaReviewGateEnabled) {
            anatomiaGate = evaluateAnatomiaReviewGate({
              analysis: initial,
              cliPath: anatomiaCliPath,
              plan,
              classification: submitted.classification,
            });
            if (anatomiaGate.status === "blocked") {
              return buildAnatomiaBlockedResult({
                request,
                gate: anatomiaGate,
                complexityDropThreshold,
                initialLeakage,
                leakage: initialLeakage,
                ci: initialCi,
                docsOnly,
                docsOrConfigOnly,
                unifiedDiff: submitted.unifiedDiff,
                changedPaths: submitted.changedPaths,
                env,
                plan,
                classification: submitted.classification,
                reviewer: externalReviewer,
                contextSource: "anatomia-review-gate-after-test-autofix",
              });
            }
          }
        }
        reviewStrategy = selectReviewStrategy({
          classification: submitted.classification,
          unifiedDiff: submitted.unifiedDiff,
          analysis: initial,
          settings,
        });
        plan = { ...plan, reviewStrategy };
        initialSecurity = await reviewSecurityScan({
          runSecurity: executeSecurity,
          worktrees,
          leakage: initialLeakage,
          ci: initialCi,
          settings,
          plan,
        });
        gateInput = {
          ...gateInput,
          initialLeakage,
          plan,
          classification: submitted.classification,
          security: initialSecurity,
          anatomiaGate,
        };
      }
      if (!stageEnabled(plan, "reviewer_autofix")) {
        const reviewed = await readChangeProfile(worktrees.head, worktrees.mergeBase);
        const finalLeakage = scanAddedDiffForLeaks(reviewed.unifiedDiff);
        if (finalLeakage.totalFindings > 0) {
          throw new Error(
            "Test autofix introduced potential information leakage; changes were discarded before commit or push.",
          );
        }
        const reviewedHeadSha = await commitAndAdvanceAutofix(
          worktrees.head,
          repoPath,
          request,
        );
        return {
          ...buildGateResult({
            ...gateInput,
            finalAnalysis: initial,
            reviewer: "skipped",
            contextSource: "cost-validation-mode",
            reviewedHeadSha,
            unifiedDiff: reviewed.unifiedDiff,
            changedPaths: reviewed.changedPaths,
            leakage: finalLeakage,
            ci: initialCi,
            docsOnly,
            docsOrConfigOnly,
            plan,
            classification: reviewed.classification,
            security: initialSecurity,
            intentReviewCompleted: true,
          }),
          humanQuestion: null,
        };
      }
      reviewTier(plan);
      let reviewer = externalReviewer;
      let investigation = null;
      if (reviewStrategy.mode === "multi-agent") {
        investigation = await reviewWithFallback({
          reviewer,
          cwd: worktrees.head,
          prompt: investigationPrompt({
            request,
            analysis: initial,
            unifiedDiff: submitted.unifiedDiff,
          }),
          timeoutMs: reviewerTimeoutMs,
          readOnly: true,
          ...reviewStrategy.investigator,
        });
        reviewer = investigation.reviewer;
        if (!investigation.ok) {
          throw reviewerFailureError("investigation", investigation);
        }
      }
      // Elegantia is a review perspective only. Its failure never stops the
      // review; the report states it instead (spec/feature/elegantia-antipattern-review.md).
      const antipatternPerspective = await fetchAntipatterns({ cwd: workspaceRoot });
      const baseReviewPrompt = buildReviewerPrompt({
        request,
        analysis: initial,
        authorContext,
        unifiedDiff: submitted.unifiedDiff.slice(0, 120_000),
        leakage: initialLeakage,
        docsOnly,
        docsOrConfigOnly,
        codeDomainRequired,
        plan,
        antipatterns: antipatternPerspective,
      });
      // The judge may edit the review worktree. Only an unchanged worktree can
      // prove that its completed review applies to request.headSha; if a crash
      // loses uncommitted autofixes, the original head must be reviewed again.
      const reviewInputFingerprint = worktreeMatchesHead
        ? await worktreeChangeFingerprint(worktrees.head)
        : null;
      const reviewResult = await reviewWithFallback({
        reviewer,
        cwd: worktrees.head,
        prompt: investigation?.ok
          ? `${baseReviewPrompt}\n\nIndependent investigation findings:\n${investigation.stdout.slice(0, 40_000)}`
          : baseReviewPrompt,
        timeoutMs: reviewerTimeoutMs,
        ...reviewStrategy.judge,
      });
      reviewer = reviewResult.reviewer;
      if (!reviewResult.ok) {
        throw reviewerFailureError("review", reviewResult);
      }
      if (reviewInputFingerprint !== null) {
        const reviewOutputFingerprint = await worktreeChangeFingerprint(worktrees.head);
        worktreeMatchesHead = reviewInputFingerprint === reviewOutputFingerprint;
      }
      // Persist the checkpoint before the remaining stages run. Everything after
      // this point is cheap to repeat; this is not. Recording it here is what
      // lets an interrupted review resume in verification mode instead of
      // paying for the model review again after every restart.
      const antipatterns = antipatternReportBlock(antipatternPerspective, reviewResult.stdout);
      gateInput = { ...gateInput, antipatterns };
      await checkpoint("review", {
        reviewer,
        plan,
        reviewerOutput: redactedReviewerOutput(reviewResult.stdout),
        antipatterns,
      });
      // レビュアーは worktree を書き換えられる。 ここから先の段階の通過は
      // request.headSha の内容が通ったことにならないので記録しない。
      worktreeMatchesHead = false;
      // The expensive intent review is deliberately single-shot. Failing tests
      // enter the narrow autofix loop and never trigger another general review.
      // Anatomia is rerun once after all edits, below, so the final domain and
      // architecture evidence still describes the bytes that are committed.
      let finalAnalysis = initial;
      let reviewed = await readChangeProfile(worktrees.head, worktrees.mergeBase);
      // The relaxation and the risk profile must follow the reviewed diff, not the
      // submitted one: an autofix that touches code makes the change no longer
      // docs/config-only, and the missing target domain has to block again.
      let finalDocsOnly = reviewed.classification.docsOnly;
      let finalDocsOrConfigOnly = reviewed.classification.docsOrConfigOnly;
      let finalCodeDomainRequired = reviewed.classification.codeDomainRequired;
      // For the same reason the plan itself has to follow the reviewed diff. A
      // plan made for a documentation edit switched the registered tests and the
      // code-analysis gating off; if the autofix introduced executable content,
      // that plan no longer describes what is about to be merged, so everything
      // decided from here on re-plans deterministically from the reviewed change.
      // An advised plan is discarded here on purpose: the advisor answered a
      // question about a change that no longer exists.
      let finalPlan = changeKindsDiffer(
        submitted.classification,
        reviewed.classification,
      )
        ? applyCostValidationMode(planReview({
            classification: reviewed.classification,
            testCases: request.testCases,
          }), settings)
        : plan;
      finalPlan = { ...finalPlan, reviewStrategy };
      // The scan still runs at most once per review pass — the pre-merge scan
      // covers whatever the reviewer added. But once the re-plan asks for the
      // vulnerability stage, the recorded outcome must stop claiming the plan
      // never wanted it, or the board reports a reason that is no longer true.
      let finalSecurity = initialSecurity.status === "skipped"
        && !stageEnabled(plan, "security_review")
        && stageEnabled(finalPlan, "security_review")
        ? skippedSecurityScan(
            "required only after the reviewer added executable content; covered by the pre-merge scan",
          )
        : initialSecurity;
      let finalCi = await executeTests({
        worktreePath: worktrees.head,
        mergeBase: worktrees.mergeBase,
        testCases: request.testCases,
        plan: finalPlan,
        targetDomains: initial.domain.targetDomains,
        headSha: request.headSha,
        augurFolder: settings.augurFolder,
        anatomiaFolder: settings.anatomiaFolder,
        env,
      });
      if (!testsPassed(finalCi)) {
        worktreeMatchesHead = false;
        const autofix = await autofixFailingTests({
          request,
          reviewer,
          worktreePath: worktrees.head,
          mergeBase: worktrees.mergeBase,
          initialCi: finalCi,
          testCases: request.testCases,
          plan: finalPlan,
          targetDomains: initial.domain.targetDomains,
          augurFolder: settings.augurFolder,
          anatomiaFolder: settings.anatomiaFolder,
          env,
          runReview: executeReview,
          runTests: executeTests,
          reviewerTimeoutMs,
          forcedReviewModel: settings.forcedReviewModel,
        });
        reviewer = autofix.reviewer;
        finalCi = autofix.ci;
        if (!testsPassed(finalCi)) {
          return {
            ...buildGateResult({
              ...gateInput,
              finalAnalysis,
              reviewer,
              contextSource: authorContext?.source ?? "pr-only",
              reviewedHeadSha: request.headSha,
              reviewerOutput: reviewResult.stdout,
              leakage: initialLeakage,
              ci: finalCi,
              docsOnly,
              docsOrConfigOnly,
              plan: finalPlan,
              security: finalSecurity,
              // The reviewed/autofixed worktree is discarded on this path.
              // A later retry must not treat its judgment as evidence for the
              // unchanged submitted head.
              intentReviewCompleted: false,
            }),
            humanQuestion: testAutofixHumanQuestion(autofix.status),
          };
        }
        reviewed = await readChangeProfile(worktrees.head, worktrees.mergeBase);
        finalDocsOnly = reviewed.classification.docsOnly;
        finalDocsOrConfigOnly = reviewed.classification.docsOrConfigOnly;
        finalCodeDomainRequired = reviewed.classification.codeDomainRequired;
        const reviewPlanChanged = changeKindsDiffer(
          submitted.classification,
          reviewed.classification,
        );
        finalPlan = reviewPlanChanged
          ? applyCostValidationMode(planReview({
              classification: reviewed.classification,
              testCases: request.testCases,
            }), settings)
          : plan;
        finalPlan = { ...finalPlan, reviewStrategy };
        if (reviewPlanChanged) {
          finalCi = await verifyAutofixPlan({
            worktreePath: worktrees.head,
            mergeBase: worktrees.mergeBase,
            testCases: request.testCases,
            plan: finalPlan,
            targetDomains: initial.domain.targetDomains,
            augurFolder: settings.augurFolder,
            anatomiaFolder: settings.anatomiaFolder,
            env,
            runTests: executeTests,
          });
          if (finalSecurity.status === "skipped"
              && stageEnabled(finalPlan, "security_review")) {
            finalSecurity = skippedSecurityScan(
              "required only after autofix added executable content; covered by the pre-merge scan",
            );
          }
        }
      }
      const finalLeakage = scanAddedDiffForLeaks(reviewed.unifiedDiff);
      if (finalLeakage.totalFindings > 0) {
        throw new Error(
          "Opposite-model autofix introduced potential information leakage; changes were discarded before commit or push.",
        );
      }
      if (!anatomiaUnavailable) {
        finalAnalysis = await executeAnalysis({
          cliPath: anatomiaCliPath,
          cwd: worktrees.head,
          base: worktrees.mergeBase,
        });
      }
      const reviewedHeadSha = await commitAndAdvanceAutofix(
        worktrees.head,
        repoPath,
        request,
      );
      const needsHuman = needsTargetDomain(
        finalAnalysis,
        finalDocsOrConfigOnly,
        finalCodeDomainRequired,
        stageEnabled(finalPlan, "anatomia_domain_review"),
      )
        || reviewResult.stdout.includes("PR_GATE_NEEDS_HUMAN");
      return {
        ...buildGateResult({
          ...gateInput,
          finalAnalysis,
          reviewer,
          contextSource: authorContext?.source ?? "pr-only",
          reviewedHeadSha,
          unifiedDiff: reviewed.unifiedDiff,
          changedPaths: reviewed.changedPaths,
          reviewerOutput: reviewResult.stdout,
          leakage: finalLeakage,
          ci: finalCi,
          docsOnly: finalDocsOnly,
          docsOrConfigOnly: finalDocsOrConfigOnly,
          plan: finalPlan,
          classification: reviewed.classification,
          security: finalSecurity,
          intentReviewCompleted: true,
        }),
        humanQuestion: needsHuman
          ? targetDomainQuestion(request.repository, request.number)
          : null,
      };
    } finally {
      await mutateWorktrees(repoPath, () => cleanupWorktrees(repoPath, worktrees));
    }
  };
}

async function resolveAuthorContext({
  settings,
  concordiaUrl,
  request,
  workspaceRoot,
  env,
  transport,
}) {
  const httpContext = await loadConcordiaContext({
    baseUrl: concordiaUrl,
    repository: request.repository,
    headRef: request.headRef,
    transport,
  });
  if (httpContext) return httpContext;
  if (!settings.concordiaContextEnabled) return null;
  return loadPersistedConcordiaContext({
    workspaceRoot,
    repository: request.repository,
    headRef: request.headRef,
    dbPath: env.CONCORDIA_DB_PATH,
  });
}
