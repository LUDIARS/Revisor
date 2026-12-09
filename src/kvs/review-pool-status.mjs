import { REVIEW_STAGES } from "../review-stage-progress.mjs";
import { internalId, POOL_QUEUE_IDS, STAGE_PHASES } from "./kvs-schema.mjs";

// 審査の段階プールの稼働と、PR ごとの段階の進み (spec/feature/kvs-signals.md の
// SPEC-KVS-SIGNALS-PROGRESS)。
//
// - ワーカーが KVS の hash に書き (TTL 60 秒、書くたびに付け直す)、サーバが読む。 置くのは
//   段階の id・数・時刻だけ。 どの PR・どのリポジトリを走らせているかは置かない (その詳細は
//   この PC のワーカーの状態ファイル `worker-state.mjs` にだけある)。
// - 稼働が変わったら `revisor:work:changed` を流し、サーバが UI へ `review_work.updated` を送る。
//   段階プールは細かく動くので、流すのは `WORK_CHANGED_MIN_INTERVAL_MS` に 1 回まで。

export const POOL_STATUS_TTL_MS = 60_000;
export const POOL_STATUS_REFRESH_MS = 20_000;
export const STAGE_PROGRESS_TTL_MS = 60_000;
export const WORK_CHANGED_MIN_INTERVAL_MS = 1_000;

const COUNTERS = Object.freeze({
  configured: (workers) => workers?.configured,
  fastLaneReserved: (workers) => workers?.fastLaneReserved,
  idle: (workers) => workers?.idle,
  running: (workers) => workers?.running,
});

function countOf(value) {
  return Number.isSafeInteger(value) && value >= 0 ? value : 0;
}

/** 段階プールの状態 (`ReviewStageWorkers.state()`) を、KVS に置く数だけの形にする。 */
export function poolStatusFields(state, at) {
  const fields = { updatedAt: at };
  for (const queue of state?.queues ?? []) {
    if (!POOL_QUEUE_IDS.includes(queue?.id)) continue;
    for (const [name, read] of Object.entries(COUNTERS)) fields[`${queue.id}.${name}`] = countOf(read(queue.workers));
    fields[`${queue.id}.queued`] = Array.isArray(queue.queued) ? queue.queued.length : 0;
  }
  return fields;
}

/** KVS の数を、UI が読む段階プールの形 (`{ queues }`) に戻す。 走っている仕事の詳細は空。 */
export function poolStateFromFields(fields, labels = {}) {
  const queues = [];
  for (const id of POOL_QUEUE_IDS) {
    if (!Object.hasOwn(fields, `${id}.configured`)) continue;
    queues.push({
      id,
      label: labels[id] ?? id,
      workers: Object.fromEntries(Object.keys(COUNTERS).map((name) => [name, countOf(fields[`${id}.${name}`])])),
      queuedCount: countOf(fields[`${id}.queued`]),
      queued: [],
      running: [],
    });
  }
  return { queues, updatedAt: fields.updatedAt ?? null, source: "kvs" };
}

/**
 * ワーカーの側。 段階プールの状態が変わるたびに `update(state)` を呼ぶ。 KVS が無ければ何もしない。
 * 稼働が止まっていても TTL が切れないように、`POOL_STATUS_REFRESH_MS` ごとに書き直す。
 */
export function createPoolStatusPublisher(kvs, {
  now = () => new Date().toISOString(),
  clock = Date.now,
  setTimeout: later = setTimeout,
  clearTimeout: cancel = clearTimeout,
  setInterval: every = setInterval,
  clearInterval: stop = clearInterval,
} = {}) {
  if (!kvs?.enabled) return { update: () => {}, close: async () => {} };
  let latest = null;
  let lastAnnouncedAt = -Infinity;
  let announceTimer = null;
  let closed = false;

  const write = () => (latest === null
    ? Promise.resolve(false)
    : kvs.call(
      "worker-pool:write",
      (port) => port.writeHash("workerPool", null, poolStatusFields(latest, now()), { ttlMs: POOL_STATUS_TTL_MS }),
      false,
    ));
  const announce = () => {
    announceTimer = null;
    lastAnnouncedAt = clock();
    return kvs.call("work-changed:publish", (port) => port.publish("workChanged", { origin: kvs.origin }), false);
  };
  const scheduleAnnounce = () => {
    if (announceTimer !== null || closed) return;
    const wait = Math.max(0, lastAnnouncedAt + WORK_CHANGED_MIN_INTERVAL_MS - clock());
    announceTimer = later(() => { void announce(); }, wait);
    announceTimer?.unref?.();
  };
  const refresh = every(() => { void write(); }, POOL_STATUS_REFRESH_MS);
  refresh?.unref?.();

  return {
    update(state) {
      if (closed) return;
      latest = state;
      void write().then(scheduleAnnounce);
    },
    async close() {
      closed = true;
      stop(refresh);
      if (announceTimer !== null) cancel(announceTimer);
      await kvs.call("worker-pool:remove", (port) => port.remove("workerPool", null), false);
      await kvs.call("work-changed:publish", (port) => port.publish("workChanged", { origin: kvs.origin }), false);
    },
  };
}

/** サーバの側。 段階プールの数を読む。 無い・読めないときは null。 */
export async function readPoolStatus(kvs, { labels } = {}) {
  if (!kvs?.enabled) return null;
  const fields = await kvs.call("worker-pool:read", (port) => port.readHash("workerPool", null), null);
  return fields ? poolStateFromFields(fields, labels) : null;
}

/** ワーカーの側。 PR 1 件の段階の進みを書く。 */
export async function recordStageProgress(kvs, { pullRequestId, stage, phase, at }) {
  // PR の id は UUID。 それ以外の形 (古い記録・テストの仮の id) は KVS に出さない。
  if (!kvs?.enabled || !internalId(pullRequestId)) return false;
  if (!REVIEW_STAGES.includes(stage) || !STAGE_PHASES.includes(phase)) return false;
  return kvs.call(
    "review-progress:write",
    (port) => port.writeHash("reviewProgress", pullRequestId, { stage, phase, at }, { ttlMs: STAGE_PROGRESS_TTL_MS }),
    false,
  );
}

/** サーバの側。 PR ごとの段階の進みを読む (走っている job の PR だけ)。 */
export async function readStageProgress(kvs, pullRequestIds) {
  if (!kvs?.enabled) return {};
  const out = {};
  for (const id of new Set(pullRequestIds.filter(internalId))) {
    const progress = await kvs.call("review-progress:read", (port) => port.readHash("reviewProgress", id), null);
    if (progress) out[id] = progress;
  }
  return out;
}
