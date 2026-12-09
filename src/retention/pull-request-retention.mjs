import { queryOne } from "../db-port.mjs";
import {
  countOrphanBlobs,
  deleteAllBlobs,
  deleteOrphanBlobs,
  hasBlobs,
  pullRequestIdsWithBlobs,
} from "../pull-request-blobs.mjs";
import { REVIEW_REPORT_VERSION_KEY } from "../pull-request-review-report.mjs";
import { isPast, pullRequestOrigin } from "./retention-policy.mjs";

// PR の記録と大きな塊の保存期間 (spec/feature/state-retention.md)。
//
//   - 塊 (解析結果・審査レポート本文): 起点から 90 日で消す。
//   - 識別子と、会話を引用しうる本文: 起点から 180 日で記録から落とす。
//   - 記録そのもの: 起点から 1 年で消す。
//
// 起点は `pullRequestOrigin` (マージ・クローズの時刻、無ければ最後の更新)。 記録を書き直しても
// `updatedAt` は動かさない (動かすと起点が先へずれ、期限が来なくなる)。 審査が走っている
// (job が queued / running の) PR には手を付けない。
//
// 1 件の処理を 1 つの書き込みのトランザクションにし、 中で記録を読み直してから判断する
// (読んだ後に別のプロセスが書き換えていても、 古い判断で消さない)。

/** 180 日で落とす項目。 値は空にした形 (UI と API が型を変えずに読める形)。 */
export const IDENTIFIER_FIELDS = Object.freeze({
  author: null,
  sessionId: null,
  noticeSessionId: null,
  fastLaneRequestedBySessionId: null,
  assignees: [],
  reviewers: [],
  // PR の本文と出典のリンクは、AI セッションの会話・Discord の発言を引用しうる。
  body: "",
  sourceLinks: [],
});

/** 記録に付ける印 (いつ何を落としたか)。 */
const RETENTION_KEY = "retention";

function withRetentionMark(record, mark) {
  return { ...record, [RETENTION_KEY]: { ...(record[RETENTION_KEY] ?? {}), ...mark } };
}

/** 識別子を落とした記録。 印が付いていれば落とし済み。 */
export function scrubIdentifiers(record, at) {
  const scrubbed = { ...record };
  for (const [field, empty] of Object.entries(IDENTIFIER_FIELDS)) {
    if (Object.hasOwn(scrubbed, field)) scrubbed[field] = structuredClone(empty);
  }
  if (scrubbed.bypassMerge && typeof scrubbed.bypassMerge === "object") {
    scrubbed.bypassMerge = { ...scrubbed.bypassMerge, actor: null };
  }
  return withRetentionMark(scrubbed, { identifiersRemovedAt: at });
}

export function identifiersRemoved(record) {
  return Boolean(record?.[RETENTION_KEY]?.identifiersRemovedAt);
}

/** 塊を落とした後の記録。 一覧の「レポートあり」の版も落とす。 */
export function withoutBlobs(record, at) {
  const { anatomia: _anatomia, reviewReport: _reviewReport, ...rest } = record;
  const light = Object.hasOwn(rest, REVIEW_REPORT_VERSION_KEY) ? { ...rest, [REVIEW_REPORT_VERSION_KEY]: null } : rest;
  return withRetentionMark(light, { blobsRemovedAt: at });
}

/**
 * 1 件の PR にすること。 `hasBlobs` はその PR が塊を持つか。
 * @returns {"delete" | "scrub_and_drop_blobs" | "scrub" | "drop_blobs" | null}
 */
export function planPullRequest(record, { cutoffs, hasBlobs }) {
  const origin = pullRequestOrigin(record);
  if (isPast(origin, cutoffs.pullRequestRecords)) return "delete";
  const scrub = isPast(origin, cutoffs.pullRequestIdentifiers) && !identifiersRemoved(record);
  const dropBlobs = isPast(origin, cutoffs.pullRequestBlobs)
    && (hasBlobs || Object.hasOwn(record, "anatomia") || Object.hasOwn(record, "reviewReport"));
  if (scrub && dropBlobs) return "scrub_and_drop_blobs";
  if (scrub) return "scrub";
  if (dropBlobs) return "drop_blobs";
  return null;
}

async function hasActiveJob(tx, id) {
  return Boolean(await queryOne(
    tx,
    "SELECT 1 AS active FROM jobs WHERE local_pr_id = ? AND status IN ('queued', 'running') LIMIT 1",
    [id],
  ));
}

async function applyPlan(tx, id, { cutoffs, at }) {
  const row = await queryOne(tx, "SELECT record FROM pull_requests WHERE id = ?", [id]);
  if (!row) return null;
  if (await hasActiveJob(tx, id)) return null;
  const record = JSON.parse(row.record);
  const plan = planPullRequest(record, { cutoffs, hasBlobs: await hasBlobs(tx, id) });
  if (plan === "delete") {
    await deleteAllBlobs(tx, id);
    await tx.exec("DELETE FROM job_previous_reviews WHERE local_pr_id = ?", [id]);
    await tx.exec("DELETE FROM pull_requests WHERE id = ?", [id]);
    return plan;
  }
  if (plan === null) return null;
  let next = record;
  if (plan === "scrub" || plan === "scrub_and_drop_blobs") next = scrubIdentifiers(next, at);
  if (plan === "drop_blobs" || plan === "scrub_and_drop_blobs") {
    await deleteAllBlobs(tx, id);
    next = withoutBlobs(next, at);
  }
  await tx.exec("UPDATE pull_requests SET record = ? WHERE id = ?", [JSON.stringify(next), id]);
  return plan;
}

function emptyCounts() {
  return { pullRequestsDeleted: 0, identifiersRemoved: 0, blobsRemoved: 0, orphanBlobsDeleted: 0 };
}

function count(counts, plan) {
  if (plan === "delete") counts.pullRequestsDeleted += 1;
  if (plan === "scrub" || plan === "scrub_and_drop_blobs") counts.identifiersRemoved += 1;
  if (plan === "drop_blobs" || plan === "scrub_and_drop_blobs") counts.blobsRemoved += 1;
}

/** 何が対象になるかだけを数える (書かない)。 */
export async function planPullRequestRetention(db, { cutoffs }) {
  const counts = emptyCounts();
  const blobs = await pullRequestIdsWithBlobs(db);
  for (const { id, record } of await db.query("SELECT id, record FROM pull_requests")) {
    count(counts, planPullRequest(JSON.parse(record), { cutoffs, hasBlobs: blobs.has(id) }));
  }
  counts.orphanBlobsDeleted = await countOrphanBlobs(db);
  return counts;
}

/** PR の保存期間を当てる。 数だけを返す (本文・id は返さない)。 */
export async function applyPullRequestRetention(db, { cutoffs, now }) {
  const counts = emptyCounts();
  const blobs = await pullRequestIdsWithBlobs(db);
  const candidates = [];
  for (const { id, record } of await db.query("SELECT id, record FROM pull_requests")) {
    if (planPullRequest(JSON.parse(record), { cutoffs, hasBlobs: blobs.has(id) }) !== null) candidates.push(id);
  }
  for (const id of candidates) {
    count(counts, await db.transaction((tx) => applyPlan(tx, id, { cutoffs, at: now() })));
  }
  counts.orphanBlobsDeleted = await db.transaction((tx) => deleteOrphanBlobs(tx));
  return counts;
}
