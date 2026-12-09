import assert from "node:assert/strict";
import test from "node:test";
import { queryOne } from "../../src/db-port.mjs";
import { JobStore } from "../../src/job-store.mjs";
import {
  BLOB_KINDS,
  BlobIntegrityError,
  convertLegacyBlobs,
  countLegacyBlobs,
  readBlob,
} from "../../src/pull-request-blobs.mjs";
import { PushHandoffStore } from "../../src/push-handoff-store.mjs";
import { getMeta, openRevisorDb } from "../../src/revisor-db.mjs";
import {
  applyRetention,
  planRetention,
  prepareStateForRetention,
  RETENTION_LAST_SUCCESS_KEY,
} from "../../src/retention/retention-sweep.mjs";
import { LocalPrStore } from "../../src/state-store.mjs";
import { revisorDbBackend } from "../helpers/revisor-db-backend.mjs";

// 大きな塊の置き場 (pull_request_blobs) と保存期間 (spec/feature/state-retention.md) の契約。
// SQLite は test/revisor-retention-contract-sqlite.test.mjs (npm test)、Postgres は
// test/db/revisor-retention-contract-postgres.test.mjs (npm run test:db) から回す。

const DAY = 86_400_000;
const START = Date.parse("2026-01-01T00:00:00.000Z");

function pullRequestInput(overrides = {}) {
  return {
    repository: "LUDIARS/Product",
    title: "Local PR",
    body: "quoted conversation",
    author: "neco",
    headRef: "feat/local",
    baseRef: "main",
    headSha: "a".repeat(40),
    baseSha: "b".repeat(40),
    sessionId: "session-1",
    assignees: ["someone"],
    reviewers: ["another"],
    sourceLinks: [{ label: "chat", url: "https://example.invalid/thread" }],
    ...overrides,
  };
}

/** 動かせる時計。 `at(ms)` で進める。 */
function clock(start = START) {
  let value = start;
  const now = () => new Date(value += 1).toISOString();
  now.set = (ms) => {
    value = ms;
  };
  return now;
}

function counter(prefix) {
  let value = 0;
  return () => `${prefix}-${++value}`;
}

export function defineRevisorRetentionContract(kind) {
  const backend = revisorDbBackend(kind);

  async function setup(t) {
    const { path, database, track } = await backend.fresh(t);
    const now = clock();
    const store = track(new LocalPrStore({ path, database, now, createId: counter("pr") }));
    const jobs = track(new JobStore({ path, database, now, createId: counter("job") }));
    await store.ready();
    await jobs.ready();
    await prepareStateForRetention({ path, database });
    const db = track(await openRevisorDb(path, { database }));
    return { path, database, now, store, jobs, db, track };
  }

  test(`[${kind}] analysis and review reports are stored compressed with their hash and attempt`, async (t) => {
    const { store, db } = await setup(t);
    const created = await store.createPullRequest(pullRequestInput());
    const anatomia = { quality: { functions: Array.from({ length: 500 }, (_, index) => ({ name: `f${index}`, complexity: 3 })) } };
    const reviewReport = { version: 1, attemptId: "job-7", headSha: "h", entries: [{ id: "e", content: "x\u0000y \u{1F600}" }] };
    await store.updatePullRequest(created.id, { jobId: "job-7", anatomia, reviewReport });
    const rows = await db.query(
      "SELECT kind, attempt_id, encoding, sha256, raw_bytes, stored_bytes FROM pull_request_blobs"
      + " WHERE pull_request_id = ? ORDER BY kind",
      [created.id],
    );
    assert.deepEqual(rows.map((row) => [row.kind, row.attempt_id, row.encoding]), [
      ["anatomia", "job-7", "gzip"],
      ["review_report", "job-7", "gzip"],
    ]);
    const analysis = rows[0];
    assert.match(analysis.sha256, /^[0-9a-f]{64}$/);
    assert.equal(Number(analysis.raw_bytes), Buffer.byteLength(JSON.stringify(anatomia)));
    assert.ok(Number(analysis.stored_bytes) < Number(analysis.raw_bytes), "the analysis is compressed");
    assert.equal(await countLegacyBlobs(db), 0, "nothing is written to the version 1 text tables");
    const full = await store.getPullRequest(created.id);
    assert.deepEqual(full.anatomia, anatomia);
    assert.deepEqual(full.reviewReport, reviewReport);
  });

  test(`[${kind}] appending an event does not read or rewrite the blobs`, async (t) => {
    const { store, db } = await setup(t);
    const created = await store.createPullRequest(pullRequestInput());
    await store.updatePullRequest(created.id, { anatomia: { a: 1 }, reviewReport: { version: 1, body: "r" } });
    const before = await db.query("SELECT kind, updated_at FROM pull_request_blobs ORDER BY kind");
    const appended = await store.appendPullRequestEvent(created.id, { event: "e", message: "m" });
    assert.equal(Object.hasOwn(appended, "anatomia"), false);
    assert.equal(Object.hasOwn(appended, "reviewReport"), false);
    assert.deepEqual(await db.query("SELECT kind, updated_at FROM pull_request_blobs ORDER BY kind"), before);
    const full = await store.getPullRequest(created.id);
    assert.deepEqual(full.anatomia, { a: 1 });
    assert.equal(full.lifecycleEvents.at(-1).message, "m");
    assert.equal((await store.listPullRequests())[0].reviewReportVersion, 1, "the list keeps the report version");
  });

  test(`[${kind}] rows left in the version 1 text tables win on read and are moved by the conversion`, async (t) => {
    const { store, db } = await setup(t);
    const created = await store.createPullRequest(pullRequestInput({ title: "legacy" }));
    await store.updatePullRequest(created.id, { jobId: "job-old", anatomia: { stale: true } });
    // 古いコードのプロセスが書いた行 (切り替えの途中) と、移し替えの前の行。
    await db.exec("INSERT INTO pull_request_anatomia (id, record) VALUES (?, ?)", [created.id, JSON.stringify({ fresh: true })]);
    await db.exec("INSERT INTO pull_request_review_reports (id, record) VALUES (?, ?)",
      [created.id, JSON.stringify({ version: 1, attemptId: "job-old", body: "legacy ?" })]);
    await db.exec("INSERT INTO pull_request_anatomia (id, record) VALUES (?, ?)", ["no-such-pr", "{}"]);
    assert.deepEqual(await readBlob(db, created.id, BLOB_KINDS.ANATOMIA), { fresh: true });
    assert.equal(await countLegacyBlobs(db), 3);
    const result = await convertLegacyBlobs(db, { now: () => "2026-02-01T00:00:00.000Z" });
    assert.deepEqual(result, { converted: 3, remaining: 0 });
    assert.deepEqual((await store.getPullRequest(created.id)).anatomia, { fresh: true });
    assert.deepEqual((await store.getPullRequest(created.id)).reviewReport, { version: 1, attemptId: "job-old", body: "legacy ?" });
    const attempts = await db.query("SELECT kind, attempt_id FROM pull_request_blobs WHERE pull_request_id = ? ORDER BY kind", [created.id]);
    assert.deepEqual(attempts.map((row) => [row.kind, row.attempt_id]), [["anatomia", "job-old"], ["review_report", "job-old"]]);
    assert.equal(await queryOne(db, "SELECT 1 AS present FROM pull_request_blobs WHERE pull_request_id = ?", ["no-such-pr"]), null,
      "an orphan legacy row is dropped instead of moved");
  });

  test(`[${kind}] a blob whose body does not match its hash is refused`, async (t) => {
    const { store, db } = await setup(t);
    const created = await store.createPullRequest(pullRequestInput());
    await store.updatePullRequest(created.id, { anatomia: { a: 1 } });
    await db.exec("UPDATE pull_request_blobs SET sha256 = ? WHERE pull_request_id = ?", ["0".repeat(64), created.id]);
    await assert.rejects(store.getPullRequest(created.id), (error) => error instanceof BlobIntegrityError);
  });

  test(`[${kind}] the retention drops blobs at 90 days, identifiers at 180 days and records at one year`, async (t) => {
    const { store, jobs, db, now } = await setup(t);
    const make = async (title, at, patch = {}) => {
      now.set(at);
      const created = await store.createPullRequest(pullRequestInput({ title, headSha: title.padEnd(40, "0") }));
      return store.updatePullRequest(created.id, { anatomia: { a: title }, reviewReport: { version: 1, body: title }, ...patch });
    };
    const evaluatedAt = START + 400 * DAY;
    const recent = await make("recent", evaluatedAt - 10 * DAY);
    const ninety = await make("ninety", evaluatedAt - 100 * DAY);
    const half = await make("half", evaluatedAt - 200 * DAY, {
      status: "merged",
      bypassMerge: { reason: "r", actor: "operator", at: "x" },
    });
    const old = await make("old", evaluatedAt - 380 * DAY, { status: "closed" });
    // マージした時刻が起点。 最後の更新が新しくても、マージから 1 年を過ぎた記録は消える。
    const mergedLongAgo = await make("merged", evaluatedAt - 370 * DAY, { status: "merged", mergedAt: new Date(evaluatedAt - 370 * DAY).toISOString() });
    now.set(evaluatedAt - DAY);
    await store.appendPullRequestEvent(mergedLongAgo.id, { event: "publish", message: "published later" });
    // 審査が走っている PR は、期限が来ていても触らない。
    const busy = await make("busy", evaluatedAt - 380 * DAY);
    await jobs.enqueue({ localPrId: busy.id, repository: "LUDIARS/Product", number: busy.number, headSha: "busy" });
    now.set(evaluatedAt);

    const plan = await planRetention(db, { nowMs: evaluatedAt });
    const result = await applyRetention(db, { nowMs: evaluatedAt });
    assert.deepEqual(
      [result.pullRequestsDeleted, result.identifiersRemoved, result.blobsRemoved],
      [2, 1, 2],
    );
    assert.deepEqual(
      [plan.pullRequestsDeleted, plan.identifiersRemoved, plan.blobsRemoved],
      [3, 1, 2],
      "the plan counts the busy PR too; the apply skips it while its review runs",
    );
    assert.equal(await getMeta(db, RETENTION_LAST_SUCCESS_KEY), new Date(evaluatedAt).toISOString());

    assert.equal(await store.getPullRequest(old.id), null);
    assert.equal(await store.getPullRequest(mergedLongAgo.id), null);
    assert.equal(await queryOne(db, "SELECT 1 AS present FROM pull_request_blobs WHERE pull_request_id = ?", [old.id]), null);
    assert.notEqual(await store.getPullRequest(busy.id), null);

    const kept = await store.getPullRequest(recent.id);
    assert.deepEqual(kept.anatomia, { a: "recent" });
    assert.equal(kept.author, "neco");

    const thinned = await store.getPullRequest(ninety.id);
    assert.equal(Object.hasOwn(thinned, "anatomia"), false);
    assert.equal(Object.hasOwn(thinned, "reviewReport"), false);
    assert.equal(thinned.author, "neco", "identifiers stay until 180 days");
    assert.equal(thinned.updatedAt, ninety.updatedAt, "the origin does not move");
    assert.ok(thinned.retention.blobsRemovedAt);
    const [listed] = (await store.listPullRequests()).filter((pr) => pr.id === ninety.id);
    assert.equal(listed.reviewReportVersion, null, "the list no longer offers a report");

    const scrubbed = await store.getPullRequest(half.id);
    assert.deepEqual(
      [scrubbed.author, scrubbed.sessionId, scrubbed.body, scrubbed.assignees, scrubbed.reviewers, scrubbed.sourceLinks],
      [null, null, "", [], [], []],
    );
    assert.equal(scrubbed.bypassMerge.actor, null);
    assert.equal(scrubbed.bypassMerge.reason, "r");
    assert.equal(scrubbed.title, "half", "the decision summary stays for one year");
    assert.equal(scrubbed.status, "merged");
    assert.ok(scrubbed.retention.identifiersRemovedAt);

    const again = await applyRetention(db, { nowMs: evaluatedAt });
    assert.deepEqual([again.pullRequestsDeleted, again.identifiersRemoved, again.blobsRemoved], [0, 0, 0], "a second run is a no-op");
  });

  test(`[${kind}] the retention removes settled jobs after 30 days and keeps running ones`, async (t) => {
    const { jobs, db, now } = await setup(t);
    now.set(START);
    const settled = await jobs.enqueue({ localPrId: "pr-1", repository: "r", number: 1, headSha: "s1",
      previousReview: { id: "pr-1", jobId: "job-0", reviewReport: { body: "x" } } });
    const running = await jobs.enqueue({ localPrId: "pr-2", repository: "r", number: 2, headSha: "s2" });
    await jobs.claimNext();
    await jobs.claimNext();
    await jobs.settle(settled.job.id, { status: "completed" });
    now.set(START + 25 * DAY);
    const young = await jobs.enqueue({ localPrId: "pr-3", repository: "r", number: 3, headSha: "s3" });
    await jobs.settle(young.job.id, { status: "failed", error: "e" });
    const result = await applyRetention(db, { nowMs: START + 40 * DAY });
    assert.equal(result.jobsDeleted, 1);
    assert.equal(await jobs.get(settled.job.id), null);
    assert.equal((await jobs.get(running.job.id)).status, "running");
    assert.equal((await jobs.get(young.job.id)).status, "failed");
  });

  test(`[${kind}] push handoffs keep only a marker after 30 days and the marker still refuses a reused id`, async (t) => {
    const { path, database, db, track } = await setup(t);
    const ledger = track(await PushHandoffStore.open(path, { database }));
    await ledger.create({ id: "op-old", repository: "LUDIARS/Product", reason: "why" }, "session-a", "digest-a", "2026-01-01T00:00:00.000Z");
    await ledger.transition("op-old", "awaiting_approval", "rejected", { approval: "a" }, "2026-01-01T00:00:01.000Z");
    await ledger.create({ id: "op-new", repository: "LUDIARS/Product", reason: "why" }, "session-b", "digest-b", "2026-02-20T00:00:00.000Z");
    const result = await applyRetention(db, { nowMs: Date.parse("2026-03-01T00:00:00.000Z") });
    assert.deepEqual([result.handoffsCleared, result.handoffMarkersDeleted], [1, 0]);
    const marker = await ledger.find("op-old");
    assert.deepEqual(
      [marker.status, marker.digest, marker.session_id, marker.document, marker.detail],
      ["rejected", "digest-a", "", { id: "op-old" }, { retention: "content_removed" }],
    );
    assert.equal(await ledger.create({ id: "op-old" }, "session-a", "digest-a", "2026-03-02T00:00:00.000Z"), false,
      "the marker keeps the id from running again");
    assert.equal((await ledger.find("op-new")).session_id, "session-b");
    const later = await applyRetention(db, { nowMs: Date.parse("2027-01-10T00:00:00.000Z") });
    assert.equal(later.handoffMarkersDeleted, 1);
    assert.equal(await ledger.find("op-old"), null);
  });
}
