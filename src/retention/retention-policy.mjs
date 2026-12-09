// Revisor の保存期間 (spec/feature/state-retention.md、持ち主の判断 D8)。
//
// 値はここだけに置く。 掃除 (`retention-sweep.mjs`)・ワーカーのログ (`worker-log-retention.mjs`)・
// 運用者の道具 (`scripts/state-retention.mjs`) はこの表を読む。

const DAY_MS = 24 * 60 * 60 * 1000;

export const RETENTION_DAYS = Object.freeze({
  /** 大きな塊 (Anatomia の解析結果・審査レポート本文)。 */
  pullRequestBlobs: 90,
  /** PR を出した人・セッションの識別子と、会話を引用しうる本文。 */
  pullRequestIdentifiers: 180,
  /** PR の記録 (状態と判定の要約)。 */
  pullRequestRecords: 365,
  /** 終わった (completed / failed) 審査の job。 */
  settledJobs: 30,
  /** push handoff の中身 (文書・セッション・経過)。 id と digest は印として残す。 */
  pushHandoffs: 30,
  /** push handoff の印 (同じ id を二度と実行しないための id と digest)。 */
  pushHandoffMarkers: 365,
  /** ワーカーのログ (`<状態の錨>.worker.log`)。 */
  workerLog: 14,
});

/** `nowMs` から `days` 日前の ISO の時刻。 記録の時刻 (ISO の UTC) と文字列で比べられる。 */
export function cutoffIso(nowMs, days) {
  return new Date(nowMs - days * DAY_MS).toISOString();
}

/** 期限の切れ目を全部まとめて出す。 */
export function retentionCutoffs(nowMs, days = RETENTION_DAYS) {
  return Object.freeze(Object.fromEntries(
    Object.entries(days).map(([name, value]) => [name, cutoffIso(nowMs, value)]),
  ));
}

function isoOrNull(value) {
  return typeof value === "string" && value ? value : null;
}

/**
 * PR の期限の起点。 マージ・クローズした PR はその時刻、 それが無い記録と開いたままの PR は
 * 最後の更新 (開いたまま放置された PR にも期限が来るように)。
 */
export function pullRequestOrigin(record) {
  const lastUpdate = isoOrNull(record?.updatedAt) ?? isoOrNull(record?.createdAt);
  if (record?.status === "merged") return isoOrNull(record.mergedAt) ?? lastUpdate;
  if (record?.status === "closed") return isoOrNull(record.closedAt) ?? lastUpdate;
  return lastUpdate;
}

/** 起点が切れ目より前か。 起点の分からない記録は期限を当てない (消してよいと分からない)。 */
export function isPast(origin, cutoff) {
  return typeof origin === "string" && origin < cutoff;
}
