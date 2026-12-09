import assert from "node:assert/strict";
import test from "node:test";
import { DbPortMisuseError, queryOne } from "../../src/db-port.mjs";
import { JobStore } from "../../src/job-store.mjs";
import { PushHandoffStore } from "../../src/push-handoff-store.mjs";
import { getMeta, openRevisorDb, setMeta, takeCounter } from "../../src/revisor-db.mjs";
import { LocalPrStore } from "../../src/state-store.mjs";
import { revisorDbBackend } from "../helpers/revisor-db-backend.mjs";

// 状態 DB の実装 (SQLite と Postgres) が同じ動きをすることの契約。
// SQLite は test/revisor-db-contract-sqlite.test.mjs (npm test)、Postgres は
// test/db/revisor-db-contract-postgres.test.mjs (npm run test:db) から同じ定義を回す。

const HEAD = "a".repeat(40);
const BASE = "b".repeat(40);

function pullRequestInput(overrides = {}) {
  return {
    repository: "LUDIARS/Product",
    title: "Local PR",
    body: "",
    author: "neco",
    headRef: "feat/local",
    baseRef: "main",
    headSha: HEAD,
    baseSha: BASE,
    ...overrides,
  };
}

function jobRequest(overrides = {}) {
  return { localPrId: "pr-1", repository: "LUDIARS/Product", number: 1, headSha: "aaa", ...overrides };
}

function counter(prefix) {
  let value = 0;
  return () => `${prefix}-${++value}`;
}

function ticking(start = Date.parse("2026-12-01T00:00:00.000Z")) {
  let value = start;
  return () => new Date(value += 1_000).toISOString();
}

export function defineRevisorDbContract(kind) {
  const backend = revisorDbBackend(kind);

  async function openStores(t, options = {}) {
    const { path, database, track } = await backend.fresh(t);
    const make = (Store, extra = {}) => track(new Store({ path, database, ...options, ...extra }));
    return { path, database, make };
  }

  async function openPort(t) {
    const { path, database, track } = await backend.fresh(t);
    return track(await openRevisorDb(path, { database }));
  }

  test(`[${kind}] the port reports its kind, commits and rolls back`, async (t) => {
    const db = await openPort(t);
    assert.equal(db.kind, backend.portKind);
    const result = await db.transaction(async (tx) => {
      assert.equal(tx.kind, backend.portKind);
      const { changes } = await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["contract-a", "1"]);
      assert.equal(changes, 1);
      return (await tx.query("SELECT value FROM meta WHERE key = ?", ["contract-a"]))[0].value;
    });
    assert.equal(result, "1");
    await assert.rejects(db.transaction(async (tx) => {
      await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["contract-b", "1"]);
      throw new Error("boom");
    }), /boom/);
    assert.equal(await getMeta(db, "contract-b"), null);
    assert.equal(await getMeta(db, "contract-a"), "1");
  });

  test(`[${kind}] a row-lock transaction commits, rolls back and reports its mode`, async (t) => {
    const db = await openPort(t);
    await db.transaction(async (tx) => {
      assert.equal(tx.mode, "rows");
      await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["rows-a", "1"]);
    }, { mode: "rows" });
    await assert.rejects(db.transaction(async (tx) => {
      await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["rows-b", "1"]);
      throw new Error("boom");
    }, { mode: "rows" }), /boom/);
    assert.equal(await getMeta(db, "rows-a"), "1");
    assert.equal(await getMeta(db, "rows-b"), null);
    await assert.rejects(db.transaction(async () => {}, { mode: "table" }), /Unknown transaction mode/);
  });

  test(`[${kind}] exec counts the changed rows and upserts keep one row`, async (t) => {
    const db = await openPort(t);
    await setMeta(db, "contract-upsert", "1");
    await setMeta(db, "contract-upsert", "2");
    assert.equal(await getMeta(db, "contract-upsert"), "2");
    assert.equal((await db.exec("UPDATE meta SET value = ? WHERE key LIKE ?", ["x", "contract-%"])).changes, 1);
    assert.equal((await db.exec("DELETE FROM meta WHERE key = ?", ["missing"])).changes, 0);
  });

  test(`[${kind}] a question mark inside a literal or a value is not a parameter`, async (t) => {
    const db = await openPort(t);
    await db.exec("INSERT INTO meta (key, value) VALUES (?, 'literal ?')", ["contract-q"]);
    await db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["contract-q2", "value ? with ?"]);
    assert.equal(await getMeta(db, "contract-q"), "literal ?");
    assert.equal(await getMeta(db, "contract-q2"), "value ? with ?");
  });

  test(`[${kind}] counts come back as numbers`, async (t) => {
    const db = await openPort(t);
    await setMeta(db, "contract-count", "1");
    const { count } = await queryOne(db, "SELECT count(*) AS count FROM meta WHERE key = ?", ["contract-count"]);
    assert.equal(count, 1);
  });

  test(`[${kind}] the outer port cannot be used inside a transaction`, async (t) => {
    const db = await openPort(t);
    await assert.rejects(db.transaction(async () => {
      await db.query("SELECT 1 AS one");
    }), DbPortMisuseError);
    await assert.rejects(db.transaction(async () => db.transaction(async () => {})), DbPortMisuseError);
  });

  test(`[${kind}] counters start at 1 and never hand out a number twice`, async (t) => {
    const db = await openPort(t);
    const taken = [];
    for (let index = 0; index < 3; index += 1) {
      taken.push(await db.transaction((tx) => takeCounter(tx, "nextFastLaneSequence")));
    }
    assert.deepEqual(taken, [1, 2, 3]);
  });

  test(`[${kind}] JSON records keep NUL, CRLF, quotes and non-BMP text exactly`, async (t) => {
    const { make } = await openStores(t, { createId: counter("pr"), now: ticking() });
    const store = make(LocalPrStore);
    const title = "nul \u0000 crlf \r\n quote ' \" backslash \\ emoji \u{1F600} ?";
    const created = await store.createPullRequest(pullRequestInput({ title, body: "\u0000".repeat(3) }));
    const reloaded = make(LocalPrStore);
    const read = await reloaded.getPullRequest(created.id);
    assert.equal(read.title, title);
    assert.equal(read.body, "\u0000".repeat(3));
  });

  test(`[${kind}] repositories register once, match case-insensitively and update in place`, async (t) => {
    const { make } = await openStores(t, { createId: counter("repo"), now: ticking() });
    const store = make(LocalPrStore);
    const first = await store.registerRepository({
      repository: "LUDIARS/Product", rootPath: "C:/work/Product", baseRef: "main", testCases: [{ name: "unit" }],
    });
    const second = await store.registerRepository({
      repository: "ludiars/product", rootPath: "C:/work/Product", baseRef: "main", testCases: [{ name: "unit" }],
    });
    assert.equal(second.id, first.id);
    assert.equal(second.createdAt, first.createdAt);
    assert.equal((await store.listRepositories()).length, 1);
    await store.updateRepositoryWorkflow("LUDIARS/Product", "plain");
    assert.equal((await make(LocalPrStore).getRepository("LUDIARS/PRODUCT")).workflow, "plain");
    assert.equal(await store.updateRepositoryWorkflow("LUDIARS/Missing", "plain"), null);
  });

  test(`[${kind}] pull requests share one number sequence, deduplicate by head and emit events`, async (t) => {
    const events = [];
    const { make } = await openStores(t, { createId: counter("pr"), now: ticking() });
    const store = make(LocalPrStore, { onEvent: (event) => events.push(event) });
    const one = await store.createPullRequest(pullRequestInput());
    const two = await store.createPullRequest(pullRequestInput({ repository: "LUDIARS/Other", headSha: "c".repeat(40) }));
    const same = await store.createPullRequestIfAbsent(pullRequestInput());
    assert.deepEqual([one.number, two.number], [1, 2]);
    assert.equal(same.created, false);
    assert.equal(same.pullRequest.id, one.id);
    const three = await store.createPullRequestIfAbsent(pullRequestInput({ headSha: "d".repeat(40) }));
    assert.equal(three.created, true);
    assert.equal(three.pullRequest.number, 3);
    assert.deepEqual(events.map((event) => event.type), Array(3).fill("pull_request.created"));
    assert.equal(Object.hasOwn(events[0], "title"), false, "events carry identifiers only");
  });

  test(`[${kind}] parallel writers from two stores never share a number`, async (t) => {
    const ids = counter("pr");
    const { make } = await openStores(t, { createId: ids, now: ticking() });
    const left = make(LocalPrStore);
    const right = make(LocalPrStore);
    const created = await Promise.all(Array.from({ length: 12 }, (_, index) =>
      (index % 2 === 0 ? left : right).createPullRequest(pullRequestInput({ headSha: `${index}`.padStart(40, "0") }))));
    assert.deepEqual(created.map((pullRequest) => pullRequest.number).sort((a, b) => a - b),
      Array.from({ length: 12 }, (_, index) => index + 1));
  });

  test(`[${kind}] updates apply patches, keep 50 events and leave the record intact`, async (t) => {
    const { make } = await openStores(t, { createId: counter("pr"), now: ticking() });
    const store = make(LocalPrStore);
    const created = await store.createPullRequest(pullRequestInput());
    const updated = await store.updatePullRequestWith(created.id, (current) => ({ checkStatus: "running", seen: current.number }));
    assert.equal(updated.checkStatus, "running");
    assert.equal(updated.seen, 1);
    const unchanged = await store.updatePullRequestWith(created.id, () => ({}));
    assert.equal(unchanged.updatedAt, updated.updatedAt);
    for (let index = 0; index < 55; index += 1) {
      await store.appendPullRequestEvent(created.id, { event: "note", message: `m${index}` });
    }
    const read = await make(LocalPrStore).getPullRequest(created.id);
    assert.equal(read.lifecycleEvents.length, 50);
    assert.equal(read.lifecycleEvents.at(-1).message, "m54");
    await assert.rejects(store.updatePullRequest("missing", { title: "x" }), /was not found/);
  });

  test(`[${kind}] analysis and review reports live apart from the list records`, async (t) => {
    const { make } = await openStores(t, { createId: counter("pr"), now: ticking() });
    const store = make(LocalPrStore);
    const created = await store.createPullRequest(pullRequestInput());
    const anatomia = { functions: [{ name: "f", complexity: 3 }] };
    const reviewReport = { version: 7, body: "report ?" };
    await store.updatePullRequest(created.id, { anatomia, reviewReport });
    const [listed] = await store.listPullRequests();
    assert.equal(Object.hasOwn(listed, "anatomia"), false);
    assert.equal(Object.hasOwn(listed, "reviewReport"), false);
    assert.equal(listed.reviewReportVersion, 7);
    const full = await make(LocalPrStore).getPullRequest(created.id);
    assert.deepEqual(full.anatomia, anatomia);
    assert.deepEqual(full.reviewReport, reviewReport);
    assert.deepEqual(await store.getPullRequestAnatomia(created.id), anatomia);
    assert.deepEqual([...(await store.readReviewReports([created.id, "missing"])).entries()], [[created.id, reviewReport]]);
    await store.updatePullRequest(created.id, { anatomia: null, reviewReport: null });
    const cleared = await store.getPullRequest(created.id);
    assert.equal(cleared.anatomia, null);
    assert.equal(cleared.reviewReport, null);
  });

  test(`[${kind}] the list version moves with PR and repository writes, not with job writes`, async (t) => {
    const { make } = await openStores(t, { createId: counter("id"), now: ticking() });
    const store = make(LocalPrStore);
    const jobs = make(JobStore);
    const initial = await store.listVersion();
    assert.match(initial, /^pr-list-v1:\d+$/);
    assert.equal(await store.listVersion(), initial, "reading does not move the version");
    const created = await store.createPullRequest(pullRequestInput());
    const afterCreate = await store.listVersion();
    assert.notEqual(afterCreate, initial);
    await jobs.enqueue(jobRequest({ localPrId: created.id }));
    assert.equal(await store.listVersion(), afterCreate, "a job write leaves the PR list alone");
    await store.registerRepository({ repository: "LUDIARS/Product", rootPath: "C:/p", baseRef: "main", testCases: [{ name: "u" }] });
    assert.notEqual(await store.listVersion(), afterCreate);
    const other = make(LocalPrStore);
    const before = await store.listVersion();
    await other.updatePullRequest(created.id, { title: "changed elsewhere" });
    assert.notEqual(await store.listVersion(), before, "another connection's commit moves the version");
  });

  test(`[${kind}] the test workflow projection and merged lookups read one snapshot`, async (t) => {
    const { make } = await openStores(t, { createId: counter("id"), now: ticking() });
    const store = make(LocalPrStore);
    await store.registerRepository({ repository: "LUDIARS/Product", rootPath: "C:/p", baseRef: "main", testCases: [{ name: "u" }] });
    const created = await store.createPullRequest(pullRequestInput());
    await store.updatePullRequest(created.id, { checkStatus: "test_ok", reviewedHeadSha: HEAD });
    const [product] = await store.testWorkflowProducts();
    assert.equal(product.status, "Open / Test OK");
    assert.equal(product.reviewedHeadSha, HEAD);
    assert.equal(await store.findMergedPullRequestByHead("LUDIARS/Product", HEAD), null);
    await store.updatePullRequest(created.id, { status: "merged" });
    assert.equal((await store.findMergedPullRequestByHead("ludiars/product", HEAD.toUpperCase())).id, created.id);
  });

  test(`[${kind}] the queue deduplicates, claims fast before standard and settles once`, async (t) => {
    const { make } = await openStores(t, { createId: counter("job"), now: ticking() });
    const jobs = make(JobStore);
    const standard = await jobs.enqueue(jobRequest({ localPrId: "pr-s", number: 1, headSha: "s" }));
    const again = await jobs.enqueue(jobRequest({ localPrId: "pr-s", number: 1, headSha: "s" }));
    assert.equal(again.created, false);
    const fastOne = await jobs.enqueue(jobRequest({ localPrId: "pr-f1", number: 2, headSha: "f1", reviewLane: "fast" }));
    const fastTwo = await jobs.enqueue(jobRequest({ localPrId: "pr-f2", number: 3, headSha: "f2", reviewLane: "fast" }));
    assert.deepEqual([fastOne.job.fastLaneSequence, fastTwo.job.fastLaneSequence], [1, 2]);
    const state = await jobs.state();
    assert.deepEqual([state.queued, state.running, state.lanes.fast, state.lanes.standard], [3, 0, 2, 1]);
    assert.equal(Object.hasOwn(state.jobs[0].request, "headSha"), false, "state reads columns only");
    const order = [];
    for (let job = await jobs.claimNext(); job; job = await jobs.claimNext()) order.push(job.id);
    assert.deepEqual(order, [fastOne.job.id, fastTwo.job.id, standard.job.id]);
    const settled = await jobs.settle(standard.job.id, { status: "completed" });
    assert.equal(settled.status, "completed");
    const late = await jobs.settle(standard.job.id, { status: "failed", error: "late" });
    assert.equal(late.status, "completed", "a settled job stays settled");
    assert.equal((await make(JobStore).get(standard.job.id)).status, "completed");
  });

  test(`[${kind}] promotion joins the tail of the fast lane`, async (t) => {
    const { make } = await openStores(t, { createId: counter("job"), now: ticking() });
    const jobs = make(JobStore);
    const standard = await jobs.enqueue(jobRequest({ localPrId: "pr-s", headSha: "s" }));
    const fast = await jobs.enqueue(jobRequest({ localPrId: "pr-f", number: 2, headSha: "f", reviewLane: "fast" }));
    const promoted = await jobs.promote("pr-s");
    assert.equal(promoted.reviewLane, "fast");
    assert.equal(promoted.fastLaneSequence, 2);
    assert.deepEqual([(await jobs.claimNext()).id, (await jobs.claimNext()).id], [fast.job.id, standard.job.id]);
    await assert.rejects(jobs.promote("pr-missing"), /was not found/);
  });

  test(`[${kind}] the previous review rides with the queued job and is dropped once settled`, async (t) => {
    const { make } = await openStores(t, { createId: counter("job"), now: ticking() });
    const jobs = make(JobStore);
    const previousReview = { id: "pr-1", jobId: "job-old", reviewReport: { body: "x".repeat(20_000) } };
    const { job } = await jobs.enqueue(jobRequest({ previousReview }));
    assert.deepEqual(job.request.previousReview, previousReview);
    const listed = (await jobs.list())[0];
    assert.equal(Object.hasOwn(listed.request, "previousReview"), false);
    assert.deepEqual(listed.request.previousReviewRef, { localPrId: "pr-1", attemptId: "job-old" });
    const claimed = await jobs.claimNext();
    assert.deepEqual(claimed.request.previousReview, previousReview);
    await jobs.settle(job.id, { status: "completed" });
    const settled = await make(JobStore).get(job.id);
    assert.equal(settled.request.previousReview ?? null, null);
  });

  test(`[${kind}] abandoning ends only the jobs of that PR and settled jobs are not trimmed by count`, async (t) => {
    const { make } = await openStores(t, { createId: counter("job"), now: ticking() });
    const jobs = make(JobStore);
    await jobs.enqueue(jobRequest({ localPrId: "pr-a", headSha: "a1" }));
    await jobs.enqueue(jobRequest({ localPrId: "pr-b", number: 2, headSha: "b1" }));
    const abandoned = await jobs.abandonForLocalPr("pr-a", "stalled");
    assert.deepEqual(abandoned.map((job) => job.error), ["stalled"]);
    await jobs.enqueue(jobRequest({ localPrId: "pr-c", number: 3, headSha: "c1" }));
    const remaining = await jobs.list();
    assert.equal(remaining.length, 3, "settled jobs leave by the retention period, not by a count");
    assert.deepEqual(remaining.map((job) => job.localPrId).sort(), ["pr-a", "pr-b", "pr-c"]);
  });

  test(`[${kind}] parallel claims from two queues never take the same job`, async (t) => {
    const { make } = await openStores(t, { createId: counter("job"), now: ticking() });
    const left = make(JobStore);
    const right = make(JobStore);
    for (let index = 0; index < 8; index += 1) {
      await left.enqueue(jobRequest({ localPrId: `pr-${index}`, number: index, headSha: `h${index}` }));
    }
    const claims = await Promise.all(Array.from({ length: 10 }, (_, index) => (index % 2 ? left : right).claimNext()));
    const ids = claims.filter(Boolean).map((job) => job.id);
    assert.equal(ids.length, 8);
    assert.equal(new Set(ids).size, 8);
  });

  test(`[${kind}] the push handoff ledger records one attempt and refuses a stale transition`, async (t) => {
    const { path, database, track } = await backend.fresh(t);
    const first = track(await PushHandoffStore.open(path, { database }));
    assert.equal(await first.create({ id: "operation", reason: "replace" }, "session", "digest", "2026-12-01T00:00:00Z"), true);
    await first.transition("operation", "awaiting_approval", "attempting", { step: 1 }, "2026-12-01T00:01:00Z");
    const second = track(await PushHandoffStore.open(path, { database }));
    assert.equal(await second.create({ id: "operation", reason: "changed" }, "other", "different", "later"), false);
    const found = await second.find("operation");
    assert.equal(found.status, "attempting");
    assert.equal(found.digest, "digest");
    assert.deepEqual(found.detail, { step: 1 });
    assert.deepEqual(found.document, { id: "operation", reason: "replace" });
    await assert.rejects(second.transition("operation", "approved", "attempting", {}, "later"), /ownership changed/);
    assert.equal(await second.find("missing"), null);
  });
}
