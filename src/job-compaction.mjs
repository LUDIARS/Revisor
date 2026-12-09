import { backfillJobColumns, saveJobRow } from "./job-columns.mjs";
import {
  detachPreviousReview,
  dropOrphanPreviousReviews,
  dropPreviousReview,
  storePreviousReview,
} from "./job-previous-review.mjs";
import { isSummarizedRequest, summarizeSettledRequest } from "./job-request-summary.mjs";
import { queryOne } from "./db-port.mjs";
import { getMeta, setMeta } from "./revisor-db.mjs";

// 既存の jobs 行を一度だけ軽くする migration。
//
// この変更より前の行は、 列が空で、 終わった job も前回の審査記録を request に抱えている
// (2026-12-07 時点で 193 件・225 MB)。 次の起動で一度だけ:
//   1. 列を埋める
//   2. 終わった job の request を要約にする (前回の審査記録を落とす)
//   3. 終わっていない job の前回の審査記録は別の表へ移す
// 行を消すのではなく、 巨大な行を小さな行へ書き直す。 落ちた分はファイル上の空き
// ページになるだけで、 ファイルを縮めるには人が `VACUUM` を行う (PR の配備の注意を参照)。

export const JOBS_COMPACTED_KEY = "jobs_compacted_v1";
const COMPACTED_KEY = JOBS_COMPACTED_KEY;
// 1 回のトランザクションで書き直す行の数。 大きい行は 1 件数十 MB あるので、
// 書き込みロックを長く握らないよう小分けにする。
const BATCH_SIZE = 10;

function isSettled(job) {
  return job.status === "completed" || job.status === "failed";
}

/** 1 行を軽くする。 書き直したら true。 */
async function compactRow(tx, id) {
  const row = await queryOne(tx, "SELECT record FROM jobs WHERE id = ?", [id]);
  if (!row) return false;
  const job = JSON.parse(row.record);
  if (isSettled(job)) {
    await dropPreviousReview(tx, id);
    if (isSummarizedRequest(job.request)) return false;
    const compacted = { ...job, id, request: summarizeSettledRequest(detachPreviousReview(job.request).request) };
    await saveJobRow(tx, compacted);
    return true;
  }
  const detached = detachPreviousReview(job.request);
  if (!detached.previousReview) return false;
  await storePreviousReview(tx, id, detached.request, detached.previousReview, job.createdAt ?? null);
  await saveJobRow(tx, { ...job, id, request: detached.request });
  return true;
}

export async function needsJobCompaction(db) {
  return !await getMeta(db, COMPACTED_KEY);
}

/**
 * 一回きりの掃除を行う。 バッチごとに別の書き込みトランザクションにする。
 * 途中で止まっても、 済んだ行は印 (要約済み・参照済み) で飛ばすので、 次の起動で続きから
 * やり直せる。 全部終わってから印を付ける。
 */
export async function compactJobs(db) {
  let rewritten = 0;
  await db.transaction((tx) => backfillJobColumns(tx));
  const ids = (await db.query("SELECT id FROM jobs ORDER BY id")).map((row) => row.id);
  for (let start = 0; start < ids.length; start += BATCH_SIZE) {
    const batch = ids.slice(start, start + BATCH_SIZE);
    rewritten += await db.transaction(async (tx) => {
      let count = 0;
      for (const id of batch) if (await compactRow(tx, id)) count += 1;
      return count;
    });
  }
  await db.transaction(async (tx) => {
    await dropOrphanPreviousReviews(tx);
    await setMeta(tx, COMPACTED_KEY, "1");
  });
  return { rewritten };
}
