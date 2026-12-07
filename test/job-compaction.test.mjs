import assert from "node:assert/strict";
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import test from "node:test";
import { JobStore } from "../src/job-store.mjs";
import { openRawRevisorDatabase } from "./helpers/raw-revisor-database.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

// 既存の jobs 行を一度だけ軽くする migration (R0-2)。 この変更より前の database は、
// jobs が (id, record) だけで、 終わった job も前回の審査記録を request に抱えている。

const BIG = "x".repeat(200_000);

function legacyJob({ id, status, previousReview = null, createdAt }) {
  return {
    id,
    key: `LUDIARS/Product#1@${id}`,
    localPrId: `pr-${id}`,
    reviewLane: "standard",
    request: {
      localPrId: `pr-${id}`,
      repository: "LUDIARS/Product",
      number: 1,
      headSha: id,
      rootPath: "/work/product",
      testCases: [{ name: "test" }],
      pullRequest: { title: "t", body: "b", narrative: null },
      reviewMode: previousReview ? "verification" : "full",
      previousReview,
      reviewLane: "standard",
    },
    status,
    attempts: status === "queued" ? 0 : 1,
    claimedPid: null,
    error: null,
    createdAt,
    updatedAt: createdAt,
    fastLaneEnteredAt: null,
    fastLaneSequence: null,
  };
}

async function legacyDatabase() {
  const directory = mkdtempSync(join(tmpdir(), "revisor-job-compaction-"));
  const path = join(directory, "revisor.db");
  const previous = { id: "pr-x", jobId: "attempt-1", anatomia: { quality: BIG }, reviewReport: { body: BIG } };
  const database = await openRawRevisorDatabase(path);
  try {
    const insert = database.prepare("INSERT INTO jobs (id, record) VALUES (?, ?)");
    insert.run("done", JSON.stringify(legacyJob({
      id: "done", status: "completed", previousReview: previous, createdAt: "2026-12-01T00:00:00.000Z",
    })));
    insert.run("broken", JSON.stringify(legacyJob({
      id: "broken", status: "failed", previousReview: previous, createdAt: "2026-12-02T00:00:00.000Z",
    })));
    insert.run("waiting", JSON.stringify(legacyJob({
      id: "waiting", status: "queued", previousReview: previous, createdAt: "2026-12-03T00:00:00.000Z",
    })));
    database.prepare("INSERT INTO meta (key, value) VALUES ('jobs_imported', '1')").run();
  } finally {
    database.close();
  }
  return { directory, path, previous };
}

function readRaw(path) {
  const database = new DatabaseSync(path, { readOnly: true });
  try {
    return {
      jobs: Object.fromEntries(database.prepare("SELECT id, status, review_lane, record FROM jobs").all()
        .map((row) => [row.id, { status: row.status, reviewLane: row.review_lane, record: row.record }])),
      previousReviews: database.prepare("SELECT job_id, attempt_id FROM job_previous_reviews").all()
        .map((row) => ({ ...row })),
      compacted: database.prepare("SELECT value FROM meta WHERE key = 'jobs_compacted_v1'").get()?.value ?? null,
    };
  } finally {
    database.close();
  }
}

test("the first open shrinks settled jobs and moves pending previous reviews aside", async () => {
  const fixture = await legacyDatabase();
  try {
    const store = new JobStore({ path: fixture.path });
    assert.equal((await store.state()).queued, 1);

    const raw = readRaw(fixture.path);
    assert.equal(raw.compacted, "1");
    for (const id of ["done", "broken"]) {
      const record = JSON.parse(raw.jobs[id].record);
      assert.equal(raw.jobs[id].status, record.status, "columns are filled from the record");
      assert.ok(raw.jobs[id].record.length < 2_000, `${id} shrank to a summary`);
      assert.equal(record.request.summarized, true);
      assert.equal(Object.hasOwn(record.request, "previousReview"), false);
      assert.deepEqual(record.request.previousReviewRef, { localPrId: `pr-${id}`, attemptId: "attempt-1" });
      assert.equal(Object.hasOwn(record.request, "testCases"), false);
    }
    // 走る前の job は、 前回の審査を別の表へ移し、 確保したときに付け戻す。
    const waiting = JSON.parse(raw.jobs.waiting.record);
    assert.equal(raw.jobs.waiting.status, "queued");
    assert.equal(raw.jobs.waiting.reviewLane, "standard");
    assert.equal(Object.hasOwn(waiting.request, "previousReview"), false);
    assert.deepEqual(waiting.request.testCases, [{ name: "test" }], "pending input is kept whole");
    assert.deepEqual(raw.previousReviews, [{ job_id: "waiting", attempt_id: "attempt-1" }]);
    const claimed = await store.claimNext();
    assert.equal(claimed.id, "waiting");
    assert.deepEqual(claimed.request.previousReview, fixture.previous);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("the compaction runs once and leaves already compacted rows alone", async () => {
  const fixture = await legacyDatabase();
  try {
    await new JobStore({ path: fixture.path }).state();
    const first = readRaw(fixture.path);
    // 印が付いた後に別のプロセスが開いても、 書き直さない。
    await new JobStore({ path: fixture.path }).state();
    assert.deepEqual(readRaw(fixture.path), first);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("an interrupted compaction resumes without rewriting finished rows twice", async () => {
  const fixture = await legacyDatabase();
  try {
    await new JobStore({ path: fixture.path }).state();
    const finished = readRaw(fixture.path);
    // 印だけを消して「途中で止まった」状態を作る。
    const database = new DatabaseSync(fixture.path);
    try {
      database.prepare("DELETE FROM meta WHERE key = 'jobs_compacted_v1'").run();
    } finally {
      database.close();
    }
    await new JobStore({ path: fixture.path }).state();
    assert.deepEqual(readRaw(fixture.path), finished);
  } finally {
    removeFixture(fixture.directory);
  }
});
