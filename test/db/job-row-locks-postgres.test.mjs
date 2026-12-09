// 審査キューの行の lock (spec/feature/kvs-signals.md の SPEC-KVS-SIGNALS-ROW-LOCKS) を Postgres で確かめる。
// テスト用のクラスタの TEST_DATABASE_URL が要る。 無ければ skip せずに失敗する。
import assert from "node:assert/strict";
import test from "node:test";
import { JobStore } from "../../src/job-store.mjs";
import { applyQueueRetention } from "../../src/retention/queue-retention.mjs";
import { openRevisorDb } from "../../src/revisor-db.mjs";
import { revisorDbBackend } from "../helpers/revisor-db-backend.mjs";

const backend = revisorDbBackend("postgres");

function counter(prefix) {
  let value = 0;
  return () => `${prefix}-${++value}`;
}

function jobRequest(index) {
  return { localPrId: `pr-${index}`, repository: "LUDIARS/Product", number: index, headSha: `h${index}` };
}

/** `operation` を、別の口のトランザクションが lock を持っている間に走らせる。 */
async function whileHolding(db, mode, hold, operation) {
  let release;
  const released = new Promise((resolve) => { release = resolve; });
  let holding;
  const held = new Promise((resolve) => { holding = resolve; });
  const transaction = db.transaction(async (tx) => {
    await hold(tx);
    holding();
    await released;
  }, { mode });
  await held;
  try {
    return await withTimeout(operation(), 5_000);
  } finally {
    release();
    await transaction;
  }
}

function withTimeout(promise, ms) {
  let timer;
  return Promise.race([
    promise,
    new Promise((_, reject) => { timer = setTimeout(() => reject(new Error(`still waiting after ${ms} ms`)), ms); }),
  ]).finally(() => clearTimeout(timer));
}

async function setup(t) {
  const { path, database, track } = await backend.fresh(t);
  const store = (extra = {}) => track(new JobStore({ path, database, createId: counter("job"), ...extra }));
  const db = track(await openRevisorDb(path, { database }));
  return { path, database, store, db, track };
}

test("[postgres] a claim does not wait for the whole-database write lock", async (t) => {
  const { store, db } = await setup(t);
  const jobs = store();
  await jobs.enqueue(jobRequest(1));
  // PR の記録の書き込みと同じ "write" のトランザクションが全体の lock を持っている間に取り出す。
  const claimed = await whileHolding(db, "write", () => Promise.resolve(), () => jobs.claimNext());
  assert.equal(claimed.localPrId, "pr-1");
  assert.equal(claimed.status, "running");
});

test("[postgres] a claim skips a job whose row another transaction holds", async (t) => {
  const { store, db } = await setup(t);
  const jobs = store();
  const first = await jobs.enqueue(jobRequest(1));
  await jobs.enqueue(jobRequest(2));
  const claimed = await whileHolding(
    db,
    "rows",
    (tx) => tx.query("SELECT id FROM jobs WHERE id = ? FOR UPDATE", [first.job.id]),
    () => jobs.claimNext(),
  );
  assert.equal(claimed.localPrId, "pr-2", "the held job is skipped, not waited for");
  const next = await jobs.claimNext();
  assert.equal(next.id, first.job.id, "the skipped job is claimed once it is free");
});

test("[postgres] the settled-job sweep and claims do not wait for each other", async (t) => {
  const { store, db } = await setup(t);
  const jobs = store({ now: () => "2026-01-01T00:00:00.000Z" });
  for (let index = 0; index < 4; index += 1) {
    const { job } = await jobs.enqueue(jobRequest(index));
    await jobs.claimNext();
    await jobs.settle(job.id, { status: "completed" });
  }
  for (let index = 10; index < 14; index += 1) await jobs.enqueue(jobRequest(index));
  const cutoffs = { settledJobs: "2026-06-01T00:00:00.000Z", pushHandoffs: "2000-01-01T00:00:00.000Z", pushHandoffMarkers: "2000-01-01T00:00:00.000Z" };
  // 取り出しが queued の行を持っている間でも、掃除は終わった行を消せる。
  const result = await whileHolding(
    db,
    "rows",
    (tx) => tx.query("SELECT id FROM jobs WHERE status = 'queued' FOR UPDATE"),
    () => applyQueueRetention(db, { cutoffs }),
  );
  assert.equal(result.jobsDeleted, 4);
  // 掃除と取り出しを並べても、互いを待たず、job は失われず、二度取られない。
  const other = store({ now: () => "2026-01-01T00:00:00.000Z" });
  const [first, , second, third, fourth] = await Promise.all([
    jobs.claimNext(),
    applyQueueRetention(db, { cutoffs }),
    other.claimNext(),
    jobs.claimNext(),
    other.claimNext(),
  ]);
  const claims = [first, second, third, fourth];
  assert.deepEqual(claims.map((job) => job.localPrId).sort(), ["pr-10", "pr-11", "pr-12", "pr-13"]);
  const state = await jobs.state();
  assert.equal(state.running, 4);
  assert.equal(state.jobs.length, 4, "only the settled jobs were swept");
});

test("[postgres] a sweep leaves a settled row that is still being settled for the next sweep", async (t) => {
  const { store, db } = await setup(t);
  const jobs = store({ now: () => "2026-01-01T00:00:00.000Z" });
  const { job } = await jobs.enqueue(jobRequest(1));
  await jobs.claimNext();
  await jobs.settle(job.id, { status: "failed", error: "e" });
  const cutoffs = { settledJobs: "2026-06-01T00:00:00.000Z", pushHandoffs: "2000-01-01T00:00:00.000Z", pushHandoffMarkers: "2000-01-01T00:00:00.000Z" };
  const result = await whileHolding(
    db,
    "rows",
    (tx) => tx.query("SELECT id FROM jobs WHERE id = ? FOR UPDATE", [job.id]),
    () => applyQueueRetention(db, { cutoffs }),
  );
  assert.equal(result.jobsDeleted, 0, "a held row is skipped, not waited for");
  assert.equal((await applyQueueRetention(db, { cutoffs })).jobsDeleted, 1);
});

test("[postgres] the same review submitted from two processes at once makes one job", async (t) => {
  const { store } = await setup(t);
  const left = store();
  const right = store();
  const results = await Promise.all(Array.from({ length: 6 }, (_, index) => (index % 2 ? left : right).enqueue(jobRequest(1))));
  assert.equal(results.filter((result) => result.created).length, 1);
  assert.equal(new Set(results.map((result) => result.job.id)).size, 1);
  assert.equal((await left.list()).length, 1);
});

test("[postgres] settling waits for a claim that holds the row and then sees it running", async (t) => {
  const { store } = await setup(t);
  const jobs = store();
  const other = store();
  const { job } = await jobs.enqueue(jobRequest(1));
  const [claimed, abandoned] = await Promise.all([
    jobs.claimNext(),
    other.abandonForLocalPr("pr-1", "stalled"),
  ]);
  const final = await jobs.get(job.id);
  assert.equal(final.status, "failed");
  assert.equal(abandoned.length, 1);
  assert.ok(claimed === null || claimed.id === job.id);
});
