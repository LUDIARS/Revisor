import { JobStore } from "../job-store.mjs";
import { countLegacyBlobs, convertLegacyBlobs } from "../pull-request-blobs.mjs";
import { PushHandoffStore } from "../push-handoff-store.mjs";
import { setMeta } from "../revisor-db.mjs";
import { LocalPrStore } from "../state-store.mjs";
import { applyPullRequestRetention, planPullRequestRetention } from "./pull-request-retention.mjs";
import { applyQueueRetention, planQueueRetention } from "./queue-retention.mjs";
import { retentionCutoffs } from "./retention-policy.mjs";

// 保存期間の掃除の 1 回分 (spec/feature/state-retention.md)。 サーバの定期の掃除
// (`retention-schedule.mjs`) と運用者の道具 (`scripts/state-retention.mjs`) が使う。
//
// 結果は数だけ (表ごとの件数)。 本文・PR の id・識別子は返さない・書き出さない。

/** 最後に掃除を終えた時刻を持つ meta の鍵。 */
export const RETENTION_LAST_SUCCESS_KEY = "retention.last_success_at";

/**
 * 掃除の前に表を揃える。 SQLite では store を開いたときの一回きりの移行 (列・表の追加) を
 * 済ませる。 Postgres は台帳の migration が当たる。
 */
export async function prepareStateForRetention({ path, database }) {
  const pullRequests = new LocalPrStore({ path, database });
  const jobs = new JobStore({ path, database });
  try {
    await pullRequests.ready();
    await jobs.ready();
    const ledger = await PushHandoffStore.open(path, { database });
    await ledger.close();
  } finally {
    await pullRequests.close();
    await jobs.close();
  }
}

/** 何が対象になるかを数える (書かない)。 */
export async function planRetention(db, { nowMs = Date.now() } = {}) {
  const cutoffs = retentionCutoffs(nowMs);
  return {
    cutoffs,
    ...await planPullRequestRetention(db, { cutoffs }),
    ...await planQueueRetention(db, { cutoffs }),
    legacyBlobsToConvert: await countLegacyBlobs(db),
  };
}

/**
 * 保存期間を当て、残っている以前の置き場の塊を新しい置き場へ移す。 期限を先に当てるので、
 * 期限を過ぎた塊は移さずに消える。 `maxConvertBatches` で 1 回に移す量を区切れる。
 */
export async function applyRetention(db, {
  nowMs = Date.now(),
  now = () => new Date().toISOString(),
  maxConvertBatches = Infinity,
} = {}) {
  const cutoffs = retentionCutoffs(nowMs);
  const pullRequests = await applyPullRequestRetention(db, { cutoffs, now });
  const queue = await applyQueueRetention(db, { cutoffs });
  const conversion = await convertLegacyBlobs(db, { maxBatches: maxConvertBatches, now });
  await setMeta(db, RETENTION_LAST_SUCCESS_KEY, new Date(nowMs).toISOString());
  return {
    ...pullRequests,
    ...queue,
    legacyBlobsConverted: conversion.converted,
    legacyBlobsRemaining: conversion.remaining,
  };
}

/** 結果を 1 行の文にする (数だけ)。 */
export function describeRetentionResult(result) {
  return Object.entries(result)
    .filter(([key]) => key !== "cutoffs")
    .map(([key, value]) => `${key}=${value}`)
    .join(" ");
}
