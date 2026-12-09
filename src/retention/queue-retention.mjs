import { queryOne } from "../db-port.mjs";
import { forUpdate } from "../db-row-lock.mjs";
import { dropOrphanPreviousReviews } from "../job-previous-review.mjs";
import { ensurePushHandoffTable } from "../push-handoff-store.mjs";

// 審査キューと push handoff の台帳の保存期間 (spec/feature/state-retention.md)。
//
//   - 終わった (completed / failed) job: 最後の更新から 30 日で消す。 走っている job は消さない。
//     以前の「200 件まで残す」はやめた (件数ではなく期限で消す)。
//   - push handoff: 最後の更新から 30 日で、文書・セッション・経過を消し、id と digest と状態だけの
//     印にする (同じ id の handoff を二度と実行しない決まり RV-HP-02 を保つため)。 印は 1 年で消す。

const SETTLED_JOBS = "status IN ('completed', 'failed') AND COALESCE(updated_at, created_at) < ?";
const JOB_BATCH = 200;

// 印に残す値。 文書は id だけ (find が読める JSON の形)、セッションは空、経過は印。
const HANDOFF_MARKER_SESSION = "";
const HANDOFF_MARKER_DETAIL = JSON.stringify({ retention: "content_removed" });
const HANDOFF_CONTENT = `session_id <> '${HANDOFF_MARKER_SESSION}' AND updated_at < ?`;
const HANDOFF_MARKERS = `session_id = '${HANDOFF_MARKER_SESSION}' AND updated_at < ?`;

async function countWhere(db, table, condition, params) {
  return Number((await queryOne(db, `SELECT count(*) AS count FROM ${table} WHERE ${condition}`, params)).count);
}

/** 何が対象になるかだけを数える (書かない)。 */
export async function planQueueRetention(db, { cutoffs }) {
  return {
    jobsDeleted: await countWhere(db, "jobs", SETTLED_JOBS, [cutoffs.settledJobs]),
    handoffsCleared: await countWhere(db, "push_handoffs", HANDOFF_CONTENT, [cutoffs.pushHandoffs]),
    handoffMarkersDeleted: await countWhere(db, "push_handoffs", HANDOFF_MARKERS, [cutoffs.pushHandoffMarkers]),
  };
}

// 終わった job の掃除は、審査キューと同じ行の lock で行う (`db-row-lock.mjs`)。 Postgres では
// 全体の書き込み lock を取らず、他が持っている行 (取り出し・終局の途中) は飛ばして次の掃除で消す。
// 取り出しは queued の行しか見ないので、掃除 (終わった行) と取り出しは同じ行を取り合わない。
async function deleteSettledJobs(db, cutoff) {
  let deleted = 0;
  for (;;) {
    const { removed, seen } = await db.transaction(async (tx) => {
      const ids = (await tx.query(
        `SELECT id FROM jobs WHERE ${SETTLED_JOBS} ORDER BY id LIMIT ?${forUpdate(tx, { skipLocked: true })}`,
        [cutoff, JOB_BATCH],
      )).map((row) => row.id);
      let count = 0;
      for (const id of ids) {
        await tx.exec("DELETE FROM job_previous_reviews WHERE job_id = ?", [id]);
        count += (await tx.exec("DELETE FROM jobs WHERE id = ?", [id])).changes;
      }
      return { removed: count, seen: ids.length };
    }, { mode: "rows" });
    deleted += removed;
    if (seen < JOB_BATCH) return deleted;
  }
}

async function clearHandoffs(db, cutoffs) {
  return db.transaction(async (tx) => {
    let cleared = 0;
    for (const { id } of await tx.query(`SELECT id FROM push_handoffs WHERE ${HANDOFF_CONTENT}`, [cutoffs.pushHandoffs])) {
      const { changes } = await tx.exec(
        "UPDATE push_handoffs SET document = ?, session_id = ?, detail = ? WHERE id = ?",
        [JSON.stringify({ id }), HANDOFF_MARKER_SESSION, HANDOFF_MARKER_DETAIL, id],
      );
      cleared += changes;
    }
    const markers = await tx.exec(`DELETE FROM push_handoffs WHERE ${HANDOFF_MARKERS}`, [cutoffs.pushHandoffMarkers]);
    return { handoffsCleared: cleared, handoffMarkersDeleted: markers.changes };
  });
}

/** 審査キューと push handoff の保存期間を当てる。 数だけを返す。 */
export async function applyQueueRetention(db, { cutoffs }) {
  // 台帳の表は handoff を初めて使うときに作られる。 まだ無い SQLite の DB でも掃除できるように揃える。
  await ensurePushHandoffTable(db);
  const jobsDeleted = await deleteSettledJobs(db, cutoffs.settledJobs);
  const previousReviewsDeleted = await db.transaction((tx) => dropOrphanPreviousReviews(tx));
  return { jobsDeleted, previousReviewsDeleted, ...await clearHandoffs(db, cutoffs) };
}
