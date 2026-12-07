import {
  fastLaneReservation,
  normalizeReviewLane,
  REVIEW_LANES,
} from "./review-lane.mjs";
import {
  describeQueueReadError,
  QueueReadBackoff,
  QueueReadUnavailableError,
} from "./queue-read-backoff.mjs";
import { serviceLog } from "./service-log.mjs";

const DEFAULT_QUEUE_CHECK_INTERVAL_MS = 250;

function wait(milliseconds) {
  return new Promise((resolve) => setTimeout(resolve, milliseconds));
}

function queuedLane(job) {
  return normalizeReviewLane(job.reviewLane ?? job.request?.reviewLane);
}

/** どの読み取りで失敗したかを、元のエラーを壊さずに持ち運ぶ。 */
class QueueReadFailure extends Error {
  constructor(operation, cause) {
    super(`Review queue ${operation} failed.`, { cause });
    this.operation = operation;
  }
}

async function readQueue(operation, read) {
  try {
    return await read();
  } catch (error) {
    throw new QueueReadFailure(operation, error);
  }
}

/**
 * Drain durable review jobs while keeping fast-lane capacity available.
 *
 * The persistent queue is shared by independent submitter processes, so a fast
 * job can arrive while standard work is already running. A short read-only check
 * keeps the reserved capacity responsive without repeatedly mutating the queue.
 *
 * キュー確認・取り出しの失敗は drain を終わらせない。走っている審査はそのまま進め、
 * 間隔を伸ばして確かめ直す。諦めるときも、走っている審査が終わるまで待ってから
 * 投げる。呼び手 (worker-command) は投げられたあとで段階プールを閉じるので、
 * 走っている審査が「pool closed」で巻き添えにならない。
 *
 * @implements SPEC-REVIEW-FAST-LANE-CAPACITY
 * @implements SPEC-DAEMONLESS-QUEUE-READ-BACKOFF
 */
export async function drainReviewJobs({
  jobs,
  concurrency,
  run,
  reservation,
  queueCheckIntervalMs = DEFAULT_QUEUE_CHECK_INTERVAL_MS,
  queueReadPolicy = {},
  logEvent = serviceLog,
  sleep = wait,
  clock = Date.now,
}) {
  if (!jobs || typeof jobs.claimNext !== "function" || typeof jobs.state !== "function") {
    throw new TypeError("Review job scheduler requires a persistent job store.");
  }
  if (typeof run !== "function") throw new TypeError("Review job scheduler requires a runner.");
  if (!Number.isInteger(concurrency) || concurrency < 1) {
    throw new TypeError("Review job concurrency must be a positive integer.");
  }
  const fastLaneSlots = fastLaneReservation(concurrency, reservation);
  const backoff = new QueueReadBackoff(queueReadPolicy);

  const active = new Set();
  let standardRunning = 0;
  let fastRunning = 0;
  let ran = 0;
  let runFailure = null;
  const standardCapacity = concurrency - fastLaneSlots;
  const fastCapacity = fastLaneSlots;

  const settleActive = () => Promise.allSettled([...active]);

  const launch = async (lane) => {
    const job = await readQueue("claimNext", () => jobs.claimNext({ reviewLane: lane }));
    if (!job) return false;
    ran += 1;
    if (lane === REVIEW_LANES.STANDARD) standardRunning += 1;
    else fastRunning += 1;
    let execution;
    execution = Promise.resolve()
      .then(() => run(job))
      // 1 件の失敗で drain から抜けると、残りの走っている審査ごとプールが閉じる。
      // 失敗は覚えておき、走っている審査が全部終わってから投げる。
      .catch((error) => { runFailure ??= { error }; })
      .finally(() => {
        active.delete(execution);
        if (lane === REVIEW_LANES.STANDARD) standardRunning -= 1;
        else fastRunning -= 1;
      });
    active.add(execution);
    return true;
  };

  const admit = async () => {
    let snapshot = await readQueue("state", () => jobs.state());
    while (active.size < concurrency) {
      const hasFast = snapshot.jobs.some((job) =>
        job.status === "queued" && queuedLane(job) === REVIEW_LANES.FAST);
      if (hasFast && fastRunning < fastCapacity && await launch(REVIEW_LANES.FAST)) {
        snapshot = await readQueue("state", () => jobs.state());
        continue;
      }
      const hasStandard = standardRunning < standardCapacity && snapshot.jobs.some((job) =>
        job.status === "queued" && queuedLane(job) === REVIEW_LANES.STANDARD);
      if (hasStandard && await launch(REVIEW_LANES.STANDARD)) {
        snapshot = await readQueue("state", () => jobs.state());
        continue;
      }
      break;
    }
    return snapshot;
  };

  for (;;) {
    if (runFailure) {
      await settleActive();
      throw runFailure.error;
    }
    let snapshot;
    try {
      snapshot = await admit();
    } catch (error) {
      if (!(error instanceof QueueReadFailure)) throw error;
      const failure = backoff.recordFailure(clock());
      // 本文・差分・job の中身は出さない。種類・回数・間隔だけ。
      const detail = {
        operation: error.operation,
        ...describeQueueReadError(error.cause),
        consecutiveFailures: failure.consecutiveFailures,
        elapsedMs: failure.elapsedMs,
        activeReviews: active.size,
      };
      if (failure.exhausted) {
        logEvent("review_queue_read_gave_up", detail, { level: "error" });
        await settleActive();
        throw new QueueReadUnavailableError({
          operation: error.operation,
          consecutiveFailures: failure.consecutiveFailures,
          elapsedMs: failure.elapsedMs,
          cause: error.cause,
        });
      }
      logEvent("review_queue_read_failed", { ...detail, nextRetryMs: failure.delayMs }, { level: "warn" });
      await sleep(failure.delayMs);
      continue;
    }
    const recovered = backoff.recordSuccess(clock());
    if (recovered) logEvent("review_queue_read_recovered", recovered);

    if (active.size === 0) {
      const heldFast = fastLaneSlots === 0
        ? snapshot.jobs.filter((job) =>
          job.status === "queued" && queuedLane(job) === REVIEW_LANES.FAST).length
        : 0;
      return heldFast > 0 ? { ran, heldFast } : { ran };
    }
    await Promise.race([
      ...active,
      sleep(queueCheckIntervalMs),
    ]);
  }
}
