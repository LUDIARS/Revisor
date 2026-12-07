import { queryOne } from "./db-port.mjs";

// 再検証の job が読む「前回の審査」を、 job の request に埋めずに別の表で持つ。
//
// 以前は request に前回の PR 記録を丸ごと埋めていたため、 終わった job が 1 件数 MB を
// 抱えたまま残り、 jobs 表 226 MB のうち 225 MB を占めた。 いまは request には参照
// (`previousReviewRef`: PR の id と、 前回の審査の試行 = 前回の job の id) だけを置き、
// 中身はこの表に置く。 中身は job が走るあいだだけ要るので、 job が終わったら消す。
//
// 中身を PR の記録から実行時に読み直さないのは、 再投入のときに PR の記録が
// `pendingReviewProjection` で初期化されるから。 前回の結果は投入の時点で写しておく。

const TABLE_SCHEMA = `
  CREATE TABLE IF NOT EXISTS job_previous_reviews (
    job_id TEXT PRIMARY KEY,
    local_pr_id TEXT,
    attempt_id TEXT,
    created_at TEXT,
    record TEXT NOT NULL
  )
`;

export async function ensurePreviousReviewTable(db) {
  const present = await queryOne(
    db,
    "SELECT 1 AS present FROM sqlite_master WHERE type = 'table' AND name = 'job_previous_reviews'",
  );
  if (!present) await db.exec(TABLE_SCHEMA);
}

function isInlinePreviousReview(value) {
  return value !== null && typeof value === "object";
}

/**
 * 投入される request から前回の審査を外し、 参照に置き換える。
 * `previousReview` は外した中身 (無ければ null)。
 */
export function detachPreviousReview(request) {
  const { previousReview = null, ...rest } = request ?? {};
  if (!isInlinePreviousReview(previousReview)) {
    return { request: { ...rest, previousReviewRef: null }, previousReview: null };
  }
  return {
    request: {
      ...rest,
      previousReviewRef: {
        localPrId: rest.localPrId ?? previousReview.id ?? null,
        attemptId: previousReview.jobId ?? null,
      },
    },
    previousReview,
  };
}

export async function storePreviousReview(tx, jobId, request, previousReview, createdAt) {
  await tx.exec(
    "INSERT INTO job_previous_reviews (job_id, local_pr_id, attempt_id, created_at, record)"
    + " VALUES (?, ?, ?, ?, ?)"
    + " ON CONFLICT(job_id) DO UPDATE SET local_pr_id = excluded.local_pr_id,"
    + " attempt_id = excluded.attempt_id, created_at = excluded.created_at, record = excluded.record",
    [
      jobId,
      request.previousReviewRef?.localPrId ?? null,
      request.previousReviewRef?.attemptId ?? null,
      createdAt,
      JSON.stringify(previousReview),
    ],
  );
}

/**
 * 走らせる job の request に前回の審査を付け戻す。
 *
 * request に中身が埋まったままの行 (この変更より前に投入された job) はそれをそのまま使う。
 * 参照があるのに中身が無い (終わった job の掃除で消えた) ときは null を渡し、
 * 再検証の側が「前回の結果が無い」と明示的に失敗する。
 */
export async function attachPreviousReview(db, job) {
  if (!job?.request) return job;
  if (isInlinePreviousReview(job.request.previousReview)) return job;
  const row = job.request.previousReviewRef
    ? await queryOne(db, "SELECT record FROM job_previous_reviews WHERE job_id = ?", [job.id])
    : null;
  return {
    ...job,
    request: { ...job.request, previousReview: row ? JSON.parse(row.record) : null },
  };
}

export async function dropPreviousReview(tx, jobId) {
  await tx.exec("DELETE FROM job_previous_reviews WHERE job_id = ?", [jobId]);
}

/** jobs に行の無い中身を消す (job を消す経路が中身を消し損ねた場合の後始末)。 */
export async function dropOrphanPreviousReviews(tx) {
  const { changes } = await tx.exec(
    "DELETE FROM job_previous_reviews WHERE job_id NOT IN (SELECT id FROM jobs)",
  );
  return changes;
}
