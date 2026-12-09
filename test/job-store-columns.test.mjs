import assert from "node:assert/strict";
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import test from "node:test";
import { JobStore } from "../src/job-store.mjs";
import { applyQueueRetention } from "../src/retention/queue-retention.mjs";
import { retentionCutoffs } from "../src/retention/retention-policy.mjs";
import { openRevisorDb } from "../src/revisor-db.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

// jobs 表を軽くする (R0-2): キューの値は列で読み、 前回の審査は参照で持ち、
// 終わった job の request は要約にする。

function storeFixture() {
  const directory = mkdtempSync(join(tmpdir(), "revisor-job-columns-"));
  let sequence = 0;
  return {
    directory,
    store: new JobStore({
      path: join(directory, "revisor.db"),
      createId: () => `job-${++sequence}`,
      now: () => new Date(1_700_000_000_000 + sequence * 1_000).toISOString(),
    }),
  };
}

function request(overrides = {}) {
  return {
    localPrId: "pr-1",
    repository: "LUDIARS/Product",
    number: 1,
    headSha: "aaa",
    rootPath: "/work/product",
    testCases: [{ name: "test", command: "npm", args: ["test"] }],
    pullRequest: { title: "t", body: "b".repeat(5_000), narrative: null },
    ...overrides,
  };
}

function previousReview() {
  return {
    id: "pr-1",
    jobId: "job-previous",
    reviewedHeadSha: "aaa",
    anatomia: { quality: "q".repeat(50_000) },
  };
}

function withRawDatabase(path, run) {
  const database = new DatabaseSync(path);
  try {
    database.exec("PRAGMA busy_timeout = 60000");
    return run(database);
  } finally {
    database.close();
  }
}

function rawRecord(path, id) {
  return withRawDatabase(path, (database) =>
    JSON.parse(database.prepare("SELECT record FROM jobs WHERE id = ?").get(id).record));
}

function previousReviewRows(path) {
  return withRawDatabase(path, (database) =>
    database.prepare("SELECT job_id, local_pr_id, attempt_id FROM job_previous_reviews ORDER BY job_id").all()
      .map((row) => ({ ...row })));
}

test("the previous review is held by reference, not inside the job request", async () => {
  const fixture = storeFixture();
  try {
    const previous = previousReview();
    const { job } = await fixture.store.enqueue(request({ previousReview: previous }));
    // 投入した側には付け戻した形を返す。
    assert.deepEqual(job.request.previousReview, previous);

    const stored = rawRecord(fixture.store.path, job.id);
    assert.equal(Object.hasOwn(stored.request, "previousReview"), false);
    assert.deepEqual(stored.request.previousReviewRef, { localPrId: "pr-1", attemptId: "job-previous" });
    assert.ok(JSON.stringify(stored).length < 10_000, "the job row stays small");
    assert.deepEqual(previousReviewRows(fixture.store.path), [
      { job_id: job.id, local_pr_id: "pr-1", attempt_id: "job-previous" },
    ]);

    // ワーカーが受け取る job と、 1 件の取得には中身が戻る。
    const claimed = await fixture.store.claimNext();
    assert.deepEqual(claimed.request.previousReview, previous);
    assert.deepEqual((await fixture.store.get(job.id)).request.previousReview, previous);
    // 確保で保存し直しても、 中身は request に戻らない。
    assert.equal(Object.hasOwn(rawRecord(fixture.store.path, job.id).request, "previousReview"), false);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("a job without a previous review carries a null reference", async () => {
  const fixture = storeFixture();
  try {
    const { job } = await fixture.store.enqueue(request());
    assert.equal(rawRecord(fixture.store.path, job.id).request.previousReviewRef, null);
    const claimed = await fixture.store.claimNext();
    assert.equal(claimed.request.previousReview, null);
    assert.deepEqual(previousReviewRows(fixture.store.path), []);
  } finally {
    removeFixture(fixture.directory);
  }
});

for (const status of ["completed", "failed"]) {
  test(`a ${status} job keeps only a summary of its request and drops the previous review`, async () => {
    const fixture = storeFixture();
    try {
      const { job } = await fixture.store.enqueue(request({
        previousReview: previousReview(),
        reviewMode: "verification",
        verificationTargets: ["tests"],
        reusedStages: ["review"],
      }));
      await fixture.store.claimNext();
      await fixture.store.settle(job.id, { status, error: status === "failed" ? "boom" : null });

      const stored = rawRecord(fixture.store.path, job.id);
      assert.equal(stored.status, status);
      assert.deepEqual(stored.request, {
        localPrId: "pr-1",
        repository: "LUDIARS/Product",
        number: 1,
        headSha: "aaa",
        reviewLane: "standard",
        reviewMode: "verification",
        verificationTargets: ["tests"],
        reusedStages: ["review"],
        previousReviewRef: { localPrId: "pr-1", attemptId: "job-previous" },
        summarized: true,
      });
      assert.deepEqual(previousReviewRows(fixture.store.path), []);
      assert.equal((await fixture.store.get(job.id)).request.previousReview, null);
    } finally {
      removeFixture(fixture.directory);
    }
  });
}

test("abandoning a stalled job also summarizes it and drops the previous review", async () => {
  const fixture = storeFixture();
  try {
    const { job } = await fixture.store.enqueue(request({ previousReview: previousReview() }));
    await fixture.store.claimNext();
    const [abandoned] = await fixture.store.abandonForLocalPr("pr-1", "stalled");
    assert.equal(abandoned.id, job.id);
    assert.equal(rawRecord(fixture.store.path, job.id).request.summarized, true);
    assert.deepEqual(previousReviewRows(fixture.store.path), []);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("queue state and claiming read the columns, never the record", async () => {
  const fixture = storeFixture();
  try {
    const settled = await fixture.store.enqueue(request());
    await fixture.store.claimNext();
    await fixture.store.settle(settled.job.id, { status: "completed" });
    const standard = await fixture.store.enqueue(request({ localPrId: "pr-2", number: 2, headSha: "bbb" }));
    const fast = await fixture.store.enqueue(request({
      localPrId: "pr-3", number: 3, headSha: "ccc", reviewLane: "fast",
    }));

    // 終わった job の record を読めない値にしても、 状態と取り出しは動く。
    withRawDatabase(fixture.store.path, (database) => {
      database.prepare("UPDATE jobs SET record = 'not json' WHERE id = ?").run(settled.job.id);
    });
    const state = await fixture.store.state();
    assert.equal(state.queued, 2);
    assert.equal(state.lanes.fast, 1);
    assert.equal(state.lanes.standard, 1);
    const listed = state.jobs.find((job) => job.id === settled.job.id);
    assert.equal(listed.status, "completed");
    assert.deepEqual(listed.request, {
      localPrId: "pr-1", repository: "LUDIARS/Product", number: 1, reviewLane: "standard",
    });

    assert.equal((await fixture.store.claimNext()).id, fast.job.id, "fast lane first");
    assert.equal((await fixture.store.claimNext({ reviewLane: "standard" })).id, standard.job.id);
    assert.equal(await fixture.store.claimNext(), null);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("the queue columns are indexed for the claim order and lookups", async () => {
  const fixture = storeFixture();
  try {
    await fixture.store.state();
    const { columns, indexes, plan } = withRawDatabase(fixture.store.path, (database) => ({
      columns: database.prepare("PRAGMA table_info(jobs)").all().map((column) => column.name),
      indexes: database.prepare("SELECT name FROM sqlite_master WHERE type = 'index' AND tbl_name = 'jobs'")
        .all().map((row) => row.name),
      plan: database.prepare("EXPLAIN QUERY PLAN SELECT id FROM jobs WHERE status = 'queued' AND review_lane = 'fast'")
        .all().map((row) => row.detail).join("\n"),
    }));
    for (const column of [
      "status", "review_lane", "job_key", "local_pr_id", "attempts",
      "claimed_pid", "created_at", "fast_lane_sequence",
    ]) {
      assert.ok(columns.includes(column), `jobs.${column}`);
    }
    for (const index of ["jobs_queue_order", "jobs_job_key", "jobs_local_pr_id", "jobs_created_at"]) {
      assert.ok(indexes.includes(index), index);
    }
    assert.match(plan, /USING (COVERING )?INDEX jobs_queue_order/);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("a row written by an older process without columns is picked up", async () => {
  const fixture = storeFixture();
  try {
    await fixture.store.state();
    // 切り替えの途中、 旧コードは (id, record) だけを INSERT OR REPLACE で書く。
    withRawDatabase(fixture.store.path, (database) => {
      database.prepare("INSERT OR REPLACE INTO jobs (id, record) VALUES (?, ?)").run("old-writer", JSON.stringify({
        id: "old-writer",
        key: "LUDIARS/Product#9@ddd",
        localPrId: "pr-9",
        reviewLane: "standard",
        request: request({ localPrId: "pr-9", number: 9, headSha: "ddd", previousReview: previousReview() }),
        status: "queued",
        attempts: 0,
        claimedPid: null,
        error: null,
        createdAt: "2026-12-07T00:00:00.000Z",
        updatedAt: "2026-12-07T00:00:00.000Z",
      }));
    });
    assert.equal((await fixture.store.state()).queued, 1);
    const claimed = await fixture.store.claimNext();
    assert.equal(claimed.id, "old-writer");
    // 旧コードが request に埋めた中身はそのまま使う。
    assert.deepEqual(claimed.request.previousReview, previousReview());
  } finally {
    removeFixture(fixture.directory);
  }
});

test("the retention removes old settled jobs together with their previous review rows", async () => {
  const fixture = storeFixture();
  try {
    const first = await fixture.store.enqueue(request({ previousReview: previousReview() }));
    // 中身を消し損ねた行を作る (掃除の経路の後始末を確かめる)。
    withRawDatabase(fixture.store.path, (database) => {
      database.prepare("UPDATE jobs SET status = 'completed' WHERE id = ?").run(first.job.id);
    });
    const queued = await fixture.store.enqueue(request({ localPrId: "pr-2", number: 2, headSha: "bbb" }));
    const db = await openRevisorDb(fixture.store.path);
    try {
      // 30 日後に掃除する。 終わった job だけが消え、待っている job は残る。
      const result = await applyQueueRetention(db, { cutoffs: retentionCutoffs(Date.parse("2024-01-01T00:00:00.000Z")) });
      assert.equal(result.jobsDeleted, 1);
    } finally {
      await db.close();
    }
    assert.equal(await fixture.store.get(first.job.id), null);
    assert.equal((await fixture.store.get(queued.job.id)).status, "queued");
    assert.deepEqual(previousReviewRows(fixture.store.path), []);
  } finally {
    removeFixture(fixture.directory);
  }
});
