import { JobStore } from "../../src/job-store.mjs";
import { PushHandoffStore } from "../../src/push-handoff-store.mjs";
import { RETENTION_LAST_SUCCESS_KEY } from "../../src/retention/retention-sweep.mjs";
import { openRevisorDb, setMeta } from "../../src/revisor-db.mjs";
import { LocalPrStore } from "../../src/state-store.mjs";

// 写しの道具のテスト用の状態 DB (合成したデータ。 本番の DB は使わない)。 アプリの口で書くので、
// 一回きりの移行の印・jobs の列・塊の表が揃った「最終形」の SQLite になる。

function counter(prefix) {
  let value = 0;
  return () => `${prefix}-${String(++value).padStart(3, "0")}`;
}

function clock() {
  let value = Date.parse("2026-11-01T00:00:00.000Z");
  return () => new Date(value += 1000).toISOString();
}

/**
 * `path` (SQLite) か `database` (Postgres) に、表のどれにも行がある状態を作る。
 * 記録の文字列に NUL は直接入らない (JSON の `\u0000` の 6 文字になる)。
 */
export async function populateState({ path, database }) {
  const now = clock();
  const store = new LocalPrStore({ path, database, legacyPath: path, now, createId: counter("pr") });
  const jobs = new JobStore({ path, database, legacyPath: path, now, createId: counter("job") });
  try {
    await store.ready();
    await jobs.ready();
    const created = [];
    for (let index = 0; index < 5; index += 1) {
      const pr = await store.createPullRequest({
        repository: "LUDIARS/Product",
        title: `change ${index}`,
        body: `quoted \u0000 text ${index} \u{1F600}`,
        author: "neco",
        headRef: `feat/${index}`,
        baseRef: "main",
        headSha: String(index).repeat(40),
        baseSha: "b".repeat(40),
      });
      created.push(pr);
      await store.updatePullRequest(pr.id, {
        jobId: `job-attempt-${index}`,
        anatomia: { quality: { functions: Array.from({ length: 50 }, (_, n) => ({ name: `f${n}`, complexity: n % 7 })) } },
        reviewReport: { version: 1, attemptId: `job-attempt-${index}`, entries: [{ id: "e", content: `report ${index}` }] },
      });
    }
    await jobs.enqueue({ localPrId: created[0].id, repository: "LUDIARS/Product", number: created[0].number, headSha: "h0" });
    await jobs.enqueue({ localPrId: created[1].id, repository: "LUDIARS/Product", number: created[1].number, headSha: "h1", reviewLane: "fast" });
    await jobs.enqueue({ localPrId: created[2].id, repository: "LUDIARS/Product", number: created[2].number, headSha: "h2", reviewLane: "fast" });
    const ledger = await PushHandoffStore.open(path, { database });
    try {
      await ledger.create({ id: "handoff-1", repository: "LUDIARS/Product", reason: "r" }, "session-1", "d".repeat(64), now());
    } finally {
      await ledger.close();
    }
    const db = await openRevisorDb(path, { database });
    try {
      await db.exec(
        "INSERT INTO job_previous_reviews (job_id, local_pr_id, attempt_id, created_at, record) VALUES (?, ?, ?, ?, ?)",
        ["job-001", created[0].id, "job-attempt-0", now(), JSON.stringify({ status: "changes_requested" })],
      );
      // 移し替えの前に残った版 1 の text の塊の行 (そのまま写る)。
      await db.exec("INSERT INTO pull_request_anatomia (id, record) VALUES (?, ?)", [created[4].id, JSON.stringify({ legacy: true })]);
      await db.exec("INSERT INTO repositories (id, record) VALUES (?, ?)",
        ["LUDIARS/Product", JSON.stringify({ name: "LUDIARS/Product", baseRef: "main" })]);
      await setMeta(db, RETENTION_LAST_SUCCESS_KEY, now());
    } finally {
      await db.close();
    }
    return { pullRequests: created };
  } finally {
    await store.close();
    await jobs.close();
  }
}
