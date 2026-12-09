import { tryAcquireLock } from "./file-lock.mjs";
import { createReviewContext } from "./review-context.mjs";
import { createPrReviewRunner } from "./runner.mjs";
import { ReviewStageWorkers } from "./review-stage-workers.mjs";
import { workerPresencePath } from "./worker-spawn.mjs";
import { clearWorkerState, writeWorkerState } from "./worker-state.mjs";
import { drainReviewJobs } from "./review-job-scheduler.mjs";
import { listenForJobWake } from "./kvs/job-wake.mjs";
import { announcePrChanged } from "./kvs/pr-change-feed.mjs";
import { createPoolStatusPublisher, recordStageProgress } from "./kvs/review-pool-status.mjs";
import { openRevisorKvs } from "./kvs/revisor-kvs.mjs";
import { holdWorkerPresence } from "./kvs/worker-presence-key.mjs";

/**
 * ワーカーの presence。 この PC のファイルの lock が正本 (起こすかどうかはこれで決まる) で、
 * 取れたら KVS にも印を置く (`kvs/worker-presence-key.mjs`)。 返すのは両方を外す関数。
 */
async function acquirePresence(presencePath, kvs) {
  const releaseFile = tryAcquireLock(presencePath, { label: "review-worker" });
  if (!releaseFile) return null;
  const marker = await holdWorkerPresence(kvs);
  return async () => {
    await marker.release();
    releaseFile();
  };
}

/** 段階の進みを KVS に書いてから、PR の記録へのチェックポイントを渡す。 */
function withProgress(kvs, phase, record, stageOf = (checkpoint) => checkpoint.stage) {
  return (checkpoint) => {
    void recordStageProgress(kvs, {
      pullRequestId: checkpoint?.localPrId,
      stage: stageOf(checkpoint),
      phase,
      at: new Date().toISOString(),
    });
    return record(checkpoint);
  };
}

/**
 * 短命ワーカー。 キューが空になるまで審査を回して終わる。
 *
 * 常駐しないので「起動時に何を拾い直すか」が単純になる: running のまま保持プロセスが
 * 居ない job がそのまま中断の証拠で、時間しきい値も前回起動の記憶も要らない。
 *
 * 走っている間は presence lock を保持し、投入側はそれを見て多重起動を避ける。
 *
 * @implements SPEC-DAEMONLESS-WORKER-DRAIN
 * @implements SPEC-PR-NARRATIVE-RECONCILIATION
 */
export async function runReviewWorker({
  cwd = process.cwd(),
  env = process.env,
  createContext = createReviewContext,
  createStageWorkers = (options) => new ReviewStageWorkers(options),
  createRunner = createPrReviewRunner,
  log = (message) => process.stdout.write(`${message}\n`),
  signalReady = () => process.send?.({ type: "ready" }),
  // キュー確認の失敗に対する再確認の間隔と諦める条件 (queue-read-backoff.mjs)。
  queueReadPolicy,
  logEvent,
  // KVS (spec/feature/kvs-signals.md)。 既定は env の設定どおりで、設定が無ければ使わない。
  openKvs = () => openRevisorKvs({ env }),
} = {}) {
  const kvs = await openKvs();
  // PR の記録を書いたら、サーバ (UI) へ PR の id だけを流す。 KVS を使わなければ何もしない。
  const context = createContext({
    cwd,
    env,
    kvs,
    onEvent: (event) => { void announcePrChanged(kvs, event?.pullRequestId); },
  });
  const presencePath = workerPresencePath(context.jobs.path);
  let release = await acquirePresence(presencePath, kvs);
  if (!release) {
    // 既に走っているワーカーが同じキューを空にする。 二重に回す意味は無い。
    signalReady();
    await kvs.close();
    return { ran: 0, skipped: true };
  }
  let stageWorkers;
  let ran = 0;
  const poolStatus = createPoolStatusPublisher(kvs);
  const wake = await listenForJobWake(kvs);
  try {
    // サーバは審査を実行しないので、 プールの状態はこのプロセスにしか無い。 UI が
    // 実際の稼働本数を出せるよう、 状態が動くたびにファイルへ書いて公開する。
    stageWorkers = createStageWorkers({
      size: context.settings.workerCount,
      fastLaneSlots: context.settings.fastLaneSlots,
      cwd,
      env,
      onStateChange: (state) => {
        writeWorkerState(context.jobs.path, state);
        poolStatus.update(state);
      },
    });
    writeWorkerState(context.jobs.path, stageWorkers.state());
    poolStatus.update(stageWorkers.state());
    const runner = createRunner({
      cwd,
      env,
      scheduleWork: (work, options) => stageWorkers.run(work, options),
      // 短命ワーカーは審査の途中で落ちうる。 段階が通るたびにチェックポイントを
      // 書いておくと、 次のワーカーは残りの段階だけを実行でき、 通過済みの
      // モデルレビューや登録テストをやり直さずに済む (spec/feature/crash-recovery.md)。
      // 段階の進みは KVS にも書く (サーバが審査の一覧に添える。 KVS を使わなければ何もしない)。
      onReviewStageCompleted: withProgress(kvs, "completed", (checkpoint) => context.reporter.reviewStageCompleted(checkpoint)),
      onReviewStageStarted: withProgress(kvs, "started", (checkpoint) => context.reporter.reviewStageStarted(checkpoint)),
      onReviewCiStarted: withProgress(kvs, "ci_started", (checkpoint) => context.reporter.reviewCiStarted(checkpoint), () => "tests"),
      onReviewCiResult: withProgress(kvs, "ci_result", (checkpoint) => context.reporter.reviewCiResult(checkpoint), () => "tests"),
      onNarrativeReconciled: ({ localPrId, ...narrative }) =>
        context.reporter.narrativeReconciled(localPrId, narrative),
    });
    // 初期化と presence 取得が済んでから ready を返す。 spawn イベントだけでは、
    // 親が先に終わった Windows の子プロセスが実行可能になった証拠にならない。
    signalReady();

    const reclaimed = await context.jobs.reclaimAbandoned();
    if (reclaimed.requeued.length > 0 || reclaimed.exhausted.length > 0) {
      log(
        `Revisor worker reclaimed abandoned jobs: requeued=${reclaimed.requeued.length}`
        + ` exhausted=${reclaimed.exhausted.length}`,
      );
    }
    for (const job of reclaimed.exhausted) {
      await context.reporter.failed({ ...job, error: job.error });
    }
    const recovered = await context.localPrService.recoverInterruptedReviews();
    log(
      `Revisor worker recovered interrupted reviews: recovered=${recovered.recovered.length}`
      + ` failed=${recovered.failed.length}`,
    );
    for (;;) {
      const drained = await drainReviewJobs({
        jobs: context.jobs,
        concurrency: context.settings.workerCount,
        reservation: context.settings.fastLaneSlots,
        run: (job) => runOne({ job, context, runner }),
        // drain は確認に失敗しても走っている審査が終わるまで戻らない。下の finally で
        // 段階プールを閉じても、走っている審査を「pool closed」で落とさない。
        ...(queueReadPolicy ? { queueReadPolicy } : {}),
        ...(logEvent ? { logEvent } : {}),
        // KVS の合図を受けている間は、確認の間隔を伸ばして合図ですぐ拾う。
        wake,
      });
      ran += drained.ran;
      // 60 秒周期のスイープの置き換え。 base が進んで squash が通るようになった Test OK は
      // 「誰かが審査を終えた直後」に拾えれば足りる。 常駐タイマーは要らない。
      const summary = await context.localPrService.sweepAutoMerge();
      if (summary.merged > 0 || summary.failed > 0) {
        log(`Revisor auto-merge sweep: merged=${summary.merged} failed=${summary.failed}`);
      }

      // 最後の claim と lock 解放の間に投入された job は、投入側からは worker が生存中に
      // 見えるため新しい子を起動しない。先に presence を解放してからキューを再確認すれば、
      // その窓の投入はこの worker が拾い、解放後の投入は投入側が新しい worker を起こす。
      await release();
      release = null;
      const queuedState = await context.jobs.state();
      if (queuedState.queued === 0) return { ran, skipped: false };
      const hasRunnableStandard = queuedState.jobs.some((job) =>
        job.status === "queued" && (job.reviewLane ?? job.request?.reviewLane) !== "fast");
      if (drained.heldFast > 0 && !hasRunnableStandard) {
        log(
          `Revisor worker held ${drained.heldFast} fast-lane job(s): no fast-lane slot is configured.`,
        );
        return { ran, skipped: false, heldFast: drained.heldFast };
      }
      release = await acquirePresence(presencePath, kvs);
      if (!release) return { ran, skipped: false };
    }
  } finally {
    await stageWorkers?.close?.();
    clearWorkerState(context.jobs.path);
    await poolStatus.close();
    wake.close();
    await release?.();
    await kvs.close();
  }
}

async function runOne({ job, context, runner }) {
  try {
    await context.reporter.running(job);
    const result = await runner(job.request);
    await context.jobs.settle(job.id, { status: "completed" });
    await context.reporter.completed({ ...job, result });
  } catch (error) {
    const message = error instanceof Error ? error.message : String(error);
    await context.jobs.settle(job.id, { status: "failed", error: message });
    // reporter 側の失敗で残りの job まで落とさない。 この job の終局は既に記録済み。
    try {
      await context.reporter.failed({ ...job, error: message });
    } catch {
      // 通知と board 反映は best-effort。
    }
  }
}
