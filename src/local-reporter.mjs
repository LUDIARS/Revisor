import { completedRiskCycle } from "./risk-reassessment.mjs";
import {
  pullRequestLifecycleMessage,
  pullRequestLifecycleTone,
} from "./pr-lifecycle-notice.mjs";
import {
  REVIEW_STAGES,
  securityStageCompleted,
  stageProgressFromResult,
  stageProgressRecord,
  withCompletedStage,
} from "./review-stage-progress.mjs";
import {
  createReviewReport,
  finalReviewReportEntry,
  reviewReportEntry,
  updateReviewReport,
} from "./review-report.mjs";

function analysisProjection(result) {
  const analysis = result?.analysis;
  if (!analysis) return null;
  return {
    domain: analysis.domain,
    quality: analysis.quality,
    architecture: analysis.architecture,
    baselineComplexityScore: result.baselineComplexityScore,
    baselineComplexityFunctionCount: result.baselineComplexityFunctionCount,
    complexityScoreDelta: result.complexityScoreDelta,
    baselineFunctionComplexity: result.baselineFunctionComplexity ?? null,
    complexityComparison: result.complexityComparison ?? null,
    source: result.analysisSource,
  };
}

function anatomiaGateProjection(result) {
  const gate = result?.anatomiaGate;
  if (!gate) return null;
  // The runner needs the CLI path and raw analysis internally, but the local PR
  // is durable and exposed through the UI API. Persist only the verdict fields
  // so workstation paths and proprietary analysis artifacts cannot leak there.
  return {
    status: gate.status,
    message: gate.message,
    reasons: Array.isArray(gate.reasons) ? gate.reasons : [],
    advisories: Array.isArray(gate.advisories) ? gate.advisories : [],
  };
}

function anatomiaGateTone(status) {
  if (status === "blocked") return "error";
  if (status === "passed") return "ok";
  return "idle";
}

/**
 * 段階チェックポイントが PR レコードへ書く成果。 `runPartialVerification` は
 * ここに書かれた前回結果を読んで、通過済み段階を実行せずに済ませる。
 */
function stageOutcomeProjection(stage, payload) {
  if (stage === "anatomia") return { anatomia: analysisProjection(payload) };
  if (stage === "tests") return { ci: payload?.ci ?? [] };
  if (stage === "security") return { security: payload?.security ?? null };
  return {
    reviewer: payload?.reviewer ?? null,
    reviewPlan: payload?.plan ?? null,
    // 再検証がモデルレビューを引き継ぐとき、判定の根拠になった本文も一緒に読めるようにする。
    reviewerOutput: payload?.reviewerOutput ?? null,
    // Elegantia の観点と AP ID 付き指摘。 再検証がモデルレビューを引き継ぐときも同じものを示す。
    antipatterns: payload?.antipatterns ?? null,
  };
}

function plannedReviewStages(job) {
  return [...new Set([
    ...(job.request.verificationTargets ?? ["anatomia", "tests", "security"]),
    ...(job.request.reviewMode === "full" ? ["review"] : []),
  ])];
}

function finishUnrunStages(report, job, reason, at) {
  let next = report;
  for (const stage of plannedReviewStages(job)) {
    const resultId = `stage:${stage}:result`;
    if (next?.entries?.some((entry) => entry.id === resultId)) continue;
    const started = next?.entries?.some((entry) => entry.id === `stage:${stage}:start`);
    next = updateReviewReport(next, {
      id: resultId, kind: "check", label: `${stage} check`, status: started ? "interrupted" : "skipped", at,
      content: started ? "The stage started, but no completed checkpoint was recorded before the review ended." : reason,
    }, { attemptId: job.id, headSha: job.request.headSha });
  }
  for (const entry of report?.entries ?? []) {
    if (!entry.id.startsWith("ci:") || !entry.id.endsWith(":start")) continue;
    const id = entry.id.replace(/:start$/, ":result");
    if (next?.entries?.some((item) => item.id === id)) continue;
    next = updateReviewReport(next, { id, kind: "check", label: entry.label, status: "interrupted", at,
      content: "The registered check started, but no result was recorded before the review ended." });
  }
  return next;
}

function checkpointStatus(stage, payload) {
  if (stage === "security") return payload?.security?.status ?? "unknown";
  return "passed";
}

// The review outcome fields owned by `completed`, cleared. A re-review resolves
// fresh refs, so the previous run's outcome must not be read as the current one.
// 段階の通過記録 (`reviewStages`) もここで捨てる。引き継ぐ段階がある再投入では
// `local-pr-service` が捨てた直後に再利用分だけを書き戻す。
//
// `mergeConflictAfterReview` is the exception in ownership: the service writes it
// on a failed merge (`local-pr-service.mjs`) rather than `completed`. It is cleared
// here because this is the only path back into review, which makes the record a
// single-use ticket — it must not survive to exempt a later, unrelated head from
// the model review (`conflictResolutionAfterReview` in `retry-review.mjs`).
export function pendingReviewProjection() {
  return {
    reviewedHeadSha: null,
    reviewer: null,
    reviewStages: null,
    reusedStages: [],
    mergeConflictAfterReview: null,
    ci: [],
    anatomia: null,
    anatomiaGate: null,
    leakage: null,
    security: null,
    reasons: [],
    advisories: [],
    humanQuestion: null,
    reviewPlan: null,
    // 再審査で前回のレビュー本文を今回の根拠として読ませない。
    reviewerOutput: null,
    antipatterns: null,
    mergeRisk: null,
    runtimeVerification: null,
    geniusGuidance: null,
    autoMerge: null,
  };
}

export class LocalPrReporter {
  constructor(store, {
    afterCompleted = null,
    notifyCompletion = null,
    notifyReviewStatus = null,
    now = () => new Date().toISOString(),
  } = {}) {
    // 現役 job 判定 (`#isCurrent`) も通知も、PR レコードを読めることが前提。
    // 読めない store を黙って受け取ると、supersession ガードが素通りして
    // 古い job が現在の審査結果を上書きする経路が復活する。
    if (
      !store
      || typeof store.updatePullRequest !== "function"
      || typeof store.getPullRequest !== "function"
    ) {
      throw new TypeError("Local PR reporter requires a readable and writable state store.");
    }
    if (notifyReviewStatus !== null && typeof notifyReviewStatus !== "function") {
      throw new TypeError("Review status notifier must be a function.");
    }
    if (typeof now !== "function") {
      throw new TypeError("Local PR reporter clock must be a function.");
    }
    this.store = store;
    this.afterCompleted = afterCompleted;
    this.notifyCompletion = notifyCompletion;
    this.notifyReviewStatus = notifyReviewStatus;
    this.now = now;
  }

  /**
   * この job が今もその PR の現役 job かを判定する。
   *
   * retry / 再投入は同じ localPrId に別 job を作るので、古い job の
   * `running` / `completed` / `failed` をそのまま書くと、新しい審査の状態を
   * 古いヘッドの結果で上書きしてしまう。 これは 60 秒周期の auto-merge sweep と
   * 噛み合うと終わらない: sweep が stale な test_ok をマージしようとして
   * `StaleReviewError` → 再投入 → 古い job が再び古い結果で test_ok を復元 →
   * 次の sweep がまた同じ判定、という無限再投入になる。
   *
   * 所有権は `queued` が書く `jobId` が正本。 ヘッド SHA も併せて見るのは、
   * job が別でも同一ヘッドを指す再投入と、ヘッドが動いた再投入を区別するため。
   */
  async #isCurrent(job) {
    const pullRequest = await this.store.getPullRequest(job.request.localPrId);
    if (!pullRequest) return false;
    if (pullRequest.jobId !== job.id) return false;
    return String(pullRequest.headSha).toLowerCase()
      === String(job.request.headSha).toLowerCase();
  }

  // 終局状態に着いたときだけ、投稿元セッションへ 1 回知らせる。通知は best-effort:
  // 送信失敗が審査結果やジョブの成否を変えてはならない (throw する reporter は
  // キューから worker 失敗として扱われる)。
  async #announce(localPrId) {
    if (!this.notifyCompletion) return;
    try {
      const pullRequest = await this.store.getPullRequest(localPrId);
      if (pullRequest) await this.notifyCompletion(pullRequest);
    } catch {
      // 通知は落としてよい。
    }
  }

  async #announceReviewStatus(event, localPrId) {
    const pullRequest = await this.store.getPullRequest(localPrId);
    if (pullRequest && typeof this.store.appendPullRequestEvent === "function") {
      await this.store.appendPullRequestEvent(localPrId, {
        event,
        message: pullRequestLifecycleMessage(event, pullRequest),
        tone: pullRequestLifecycleTone(event),
      });
    }
    if (!this.notifyReviewStatus) return;
    try {
      if (pullRequest) await this.notifyReviewStatus(event, pullRequest);
    } catch {
      // Discord status is best-effort and must not change the review verdict.
    }
  }

  async queued(job) {
    await this.store.updatePullRequest(job.request.localPrId, {
      jobId: job.id,
      checkStatus: "queued",
      reviewLane: job.request.reviewLane ?? "standard",
      reviewReport: createReviewReport({
        attemptId: job.id,
        headSha: job.request.headSha,
        at: this.now(),
        content: "Review queued.",
      }),
    });
  }

  async running(job) {
    if (!await this.#isCurrent(job)) return;
    const pullRequest = await this.store.getPullRequest(job.request.localPrId);
    let reviewReport = pullRequest.reviewReport;
    const at = this.now();
    reviewReport = updateReviewReport(reviewReport, {
      id: "review-start", kind: "review", label: "Review started", status: "running", at,
      content: "Review worker started.",
    }, { attemptId: job.id, headSha: job.request.headSha });
    // worker が受け持った時点ではまだどの段階も動いていない。 実行中と書くと、
    // 落ちた審査の報告で走っていない段階まで走ったように読めてしまう。
    for (const stage of plannedReviewStages(job)) {
      reviewReport = updateReviewReport(reviewReport, {
        id: `stage:${stage}`, kind: "check", label: `${stage} check`, status: "queued", at,
        content: "Check queued.",
      });
    }
    for (const stage of job.request.reusedStages ?? []) {
      reviewReport = updateReviewReport(reviewReport, {
        id: `stage:${stage}:result`, kind: "check", label: `${stage} check`, status: "skipped", at,
        content: "Reused from an equivalent completed review stage.",
      });
    }
    await this.store.updatePullRequest(job.request.localPrId, {
      checkStatus: "running",
      reviewReport,
    });
  }

  async reviewStageStarted({ localPrId, jobId, stage, headSha, at }) {
    if (!REVIEW_STAGES.includes(stage)) throw new Error(`Unknown review stage '${stage}'.`);
    const pullRequest = await this.store.getPullRequest(localPrId);
    if (!pullRequest || pullRequest.jobId !== jobId
      || String(pullRequest.headSha).toLowerCase() !== String(headSha).toLowerCase()) return;
    await this.store.updatePullRequest(localPrId, {
      reviewReport: updateReviewReport(pullRequest.reviewReport, {
        id: `stage:${stage}:start`, kind: "check", label: `${stage} check`, status: "running",
        at: at ?? this.now(), content: "Check started.",
      }, { attemptId: jobId, headSha }),
    });
  }

  async reviewCiStarted({ localPrId, jobId, headSha, check, at }) {
    await this.#recordCiProgress({ localPrId, jobId, headSha, check, at, phase: "start" });
  }

  async reviewCiResult({ localPrId, jobId, headSha, check, at }) {
    await this.#recordCiProgress({ localPrId, jobId, headSha, check, at, phase: "result" });
  }

  async #recordCiProgress({ localPrId, jobId, headSha, check, phase, at }) {
    const pullRequest = await this.store.getPullRequest(localPrId);
    if (!pullRequest || pullRequest.jobId !== jobId
      || String(pullRequest.headSha).toLowerCase() !== String(headSha).toLowerCase()) return;
    const name = String(check?.name ?? "registered-check");
    const isStart = phase === "start";
    await this.store.updatePullRequest(localPrId, {
      reviewReport: updateReviewReport(pullRequest.reviewReport, {
        id: `ci:${name}:${phase}`, kind: "check", label: name,
        status: isStart ? "running" : String(check?.status ?? "unknown"), at: at ?? this.now(),
        content: isStart ? "Registered check started." : check,
      }, { attemptId: jobId, headSha }),
    });
  }

  /**
   * Checkpoint written the moment a review stage passes, ahead of the remaining
   * stages. `checkStatus` deliberately stays `running`: the review is not
   * finished, only this stage is. If the process dies after this point,
   * `retryReviewScope` sees the stage as passed for this head and the requeued
   * review runs only what is left (spec/feature/crash-recovery.md).
   *
   * 書き込むのは通過フラグと、その段階の成果だけ。判定 (`checkStatus` / `reasons`)
   * には触れない — 通っていない段階が通ったように見えてはならない。
   */
  async reviewStageCompleted({ localPrId, jobId, stage, headSha, ...payload }) {
    if (!REVIEW_STAGES.includes(stage)) {
      throw new Error(`Unknown review stage '${stage}'.`);
    }
    const pullRequest = await this.store.getPullRequest(localPrId);
    if (
      !pullRequest
      || (jobId != null && pullRequest.jobId !== jobId)
      || String(pullRequest.headSha).toLowerCase() !== String(headSha).toLowerCase()
    ) {
      return;
    }
    const detail = reviewReportEntry(stage, payload);
    await this.store.updatePullRequest(localPrId, {
      ...stageOutcomeProjection(stage, payload),
      // `reviewedHeadSha` はここでは書かない。あれはマージ時の陳腐化判定が読む
      // 「審査を通り切ったヘッド」で、段階の通過とは意味が違う (完走時に `completed`
      // が書く)。段階がどのヘッドを通したかは `reviewStages` 側が正本。
      reviewStages: stage === "security" && !securityStageCompleted(payload?.security)
        ? stageProgressRecord(pullRequest)
        : withCompletedStage(stageProgressRecord(pullRequest), stage, headSha, this.now()),
      reviewReport: updateReviewReport(pullRequest.reviewReport, {
        id: `stage:${stage}:result`,
        ...detail,
        status: checkpointStatus(stage, payload),
        at: this.now(),
      }, {
        // Older direct callers predate reviewReport. Keep their checkpoint
        // durable without treating a missing job id as the current job.
        attemptId: pullRequest.jobId ?? jobId ?? `legacy:${headSha}`,
        headSha,
      }),
    });
  }

  /**
   * 審査冒頭の LLM 整合結果を PR レコードへ反映する。審査の判定
   * (checkStatus / reasons) には一切触れない。
   *
   * @implements SPEC-PR-NARRATIVE-RECONCILIATION
   */
  async narrativeReconciled(localPrId, { headSha, title, body }) {
    const pullRequest = await this.store.getPullRequest(localPrId);
    if (!pullRequest) return;
    if (
      typeof headSha !== "string"
      || typeof body !== "string"
      || !body
      || !(title === null || (typeof title === "string" && title))
    ) {
      return;
    }
    if (String(pullRequest.headSha).toLowerCase() !== String(headSha).toLowerCase()) return;
    await this.store.updatePullRequest(localPrId, {
      ...(typeof title === "string" ? { title } : {}),
      body,
      narrative: {
        headSha,
        adjustedTitle: typeof title === "string",
        at: this.now(),
      },
    });
    if (typeof this.store.appendPullRequestEvent === "function") {
      await this.store.appendPullRequestEvent(localPrId, {
        event: "narrative",
        message: typeof title === "string"
          ? `タイトルを内容に合わせて更新し、解説を追加しました (旧: ${pullRequest.title})`
          : "本文に解説を追加しました",
        tone: "idle",
      });
    }
  }

  async completed(job) {
    // 追い越された job の結果は診断用にキュー側の履歴へ残るだけで、PR の現在の
    // 判定にも通知にも反映しない。 自動マージも同様: 古いヘッドの test_ok で
    // マージを走らせない。
    if (!await this.#isCurrent(job)) return;
    const passed = job.result?.conclusion === "success";
    const pullRequest = await this.store.getPullRequest(job.request.localPrId);
    await this.store.updatePullRequest(job.request.localPrId, {
      ...completedRiskCycle(pullRequest, job),
      checkStatus: passed ? "test_ok" : "action_required",
      reviewedHeadSha: job.result?.reviewedHeadSha ?? job.request.headSha,
      reviewer: job.result?.reviewer ?? null,
      // 完走時の書き込みは途中のチェックポイントを置き換える正本。 追加の状態では
      // ないので、段階の通過は結果からもう一度組み立て直す。
      reviewStages: stageProgressFromResult(
        job.result,
        job.result?.reviewedHeadSha ?? job.request.headSha,
        this.now(),
      ),
      // どの段階を再利用したかは判定の前提そのものなので、結果と一緒に残す。
      reusedStages: job.result?.reusedStages ?? job.request?.reusedStages ?? [],
      ci: job.result?.ci ?? [],
      anatomia: analysisProjection(job.result),
      anatomiaGate: anatomiaGateProjection(job.result),
      leakage: job.result?.leakage ?? null,
      security: job.result?.security ?? null,
      reasons: job.result?.reasons ?? [],
      advisories: job.result?.advisories ?? [],
      humanQuestion: job.result?.humanQuestion ?? null,
      reviewPlan: job.result?.plan ?? null,
      reviewerOutput: job.result?.reviewerOutput ?? null,
      antipatterns: job.result?.antipatterns ?? null,
      mergeRisk: job.result?.mergeRisk ?? null,
      runtimeVerification: job.result?.runtimeVerification ?? null,
      geniusGuidance: job.result?.geniusGuidance ?? null,
      reviewReport: finishUnrunStages(updateReviewReport(pullRequest.reviewReport, {
        id: "final",
        ...finalReviewReportEntry(job.result),
        at: this.now(),
      }, { attemptId: job.id, headSha: job.request.headSha }), job,
      "Not run because the review reached its terminal result.", this.now()),
    });
    if (job.result?.anatomiaGate && typeof this.store.appendPullRequestEvent === "function") {
      await this.store.appendPullRequestEvent(job.request.localPrId, {
        event: "anatomia_gate",
        message: job.result.anatomiaGate.message,
        tone: anatomiaGateTone(job.result.anatomiaGate.status),
      });
    }
    // 審査結果とマージは別イベント。自動マージより先に Test OK / 失敗を知らせる。
    await this.#announceReviewStatus(
      passed ? "review_passed" : "review_failed",
      job.request.localPrId,
    );
    // Automatic merging is a post-review decision, so it hangs off the completed
    // projection rather than the runner: the runner executes in a worker process
    // and owns no local Git ref advancement beyond the reviewed head.
    // A refused or failed automatic merge must not turn a successful review into
    // a failed job: the queue treats a throwing reporter as a worker failure.
    if (this.afterCompleted) {
      try {
        await this.afterCompleted(job.request.localPrId);
      } catch {
        // The attempt records its own outcome on the pull request.
      }
    }
    // 自動マージの後に送る: マージ済みかどうかまで含めた最終状態を 1 通で伝える。
    await this.#announce(job.request.localPrId);
  }

  async failed(job) {
    // 追い越された job の失敗で現在の審査を `failed` に落とすと、投稿元には
    // 古いヘッドの失敗通知が届き、board 上も進行中の審査が失敗に見える。
    if (!await this.#isCurrent(job)) return;
    const pullRequest = await this.store.getPullRequest(job.request.localPrId);
    await this.store.updatePullRequest(job.request.localPrId, {
      ...completedRiskCycle(pullRequest, job, true),
      checkStatus: "failed",
      error: job.error || "The local review worker failed.",
      reviewReport: finishUnrunStages(updateReviewReport(pullRequest.reviewReport, {
        id: "final",
        ...finalReviewReportEntry(null, job.error || "The local review worker failed."),
        at: this.now(),
      }, { attemptId: job.id, headSha: job.request.headSha }), job,
      "Not run because the review worker failed.", this.now()),
    });
    await this.#announceReviewStatus("review_failed", job.request.localPrId);
    if (job.request.riskReassessment === true && this.afterCompleted) {
      try { await this.afterCompleted(job.request.localPrId); }
      catch { /* The PR retains the failed cycle for reconciliation. */ }
    }
    // 失敗も終局状態。ここで黙ると投稿側は running のまま待ち続ける。
    await this.#announce(job.request.localPrId);
  }
}
