// KVS の口と合図を、テスト用の Garnet (garnet-test、CI では services の Redis 互換) で確かめる
// (spec/feature/kvs-signals.md)。 TEST_KVS_URL が要る。 無ければ skip せずに失敗する。
//
// キーはすべて `@ludiars/test-db` がくれる接頭辞 (`test:revisor:...:`) の下に置き、終わったら道具が消す。
import assert from "node:assert/strict";
import test from "node:test";
import { useKeyPrefix } from "@ludiars/test-db/node-test";
import { announceJobQueued, listenForJobWake } from "../../src/kvs/job-wake.mjs";
import { KvsTarget } from "../../src/kvs/kvs-target.mjs";
import { announcePrChanged, relayPrChanges } from "../../src/kvs/pr-change-feed.mjs";
import { createPoolStatusPublisher, readPoolStatus, readStageProgress, recordStageProgress } from "../../src/kvs/review-pool-status.mjs";
import { openRevisorKvs } from "../../src/kvs/revisor-kvs.mjs";
import { holdWorkerPresence, workerPresenceSeen } from "../../src/kvs/worker-presence-key.mjs";

const keys = useKeyPrefix({ namespace: "revisor" });
const PR_ID = "0b5c6c1e-3f0e-4c55-9d7a-2a0f2b8f4e11";

async function openKvs(t) {
  const kvs = await openRevisorKvs({ target: new KvsTarget(keys.url), prefix: keys.prefix, log: () => {} });
  t.after(() => kvs.close());
  await waitFor(() => kvs.available() && kvs.listening());
  return kvs;
}

async function waitFor(condition, ms = 5_000) {
  const until = Date.now() + ms;
  while (!condition()) {
    if (Date.now() > until) throw new Error("the test KVS did not become ready");
    await new Promise((resolve) => setTimeout(resolve, 20));
  }
}

async function rawClient(t) {
  const Redis = (await import("ioredis")).default;
  const client = new Redis(keys.url, { enableReadyCheck: false, lazyConnect: true, maxRetriesPerRequest: 1 });
  await client.connect();
  t.after(() => client.disconnect());
  return client;
}

test("[kvs] every key the signals write sits under the test prefix and has a TTL", async (t) => {
  const kvs = await openKvs(t);
  const presence = await holdWorkerPresence(kvs);
  const pool = createPoolStatusPublisher(kvs);
  pool.update({ queues: [{ id: "review", workers: { configured: 1, idle: 0, running: 1 }, queued: [] }] });
  assert.equal(await recordStageProgress(kvs, { pullRequestId: PR_ID, stage: "review", phase: "started", at: "2026-12-09T00:00:00.000Z" }), true);
  await new Promise((resolve) => setTimeout(resolve, 100));
  const client = await rawClient(t);
  let cursor = "0";
  const found = [];
  do {
    const [next, batch] = await client.scan(cursor, "MATCH", `${keys.prefix}*`, "COUNT", 100);
    cursor = next;
    found.push(...batch);
  } while (cursor !== "0");
  assert.deepEqual(found.map((key) => key.slice(keys.prefix.length)).sort(), [
    `review:progress:${PR_ID}`,
    "worker:pool",
    "worker:presence",
  ]);
  for (const key of found) {
    const ttl = await client.pttl(key);
    assert.ok(ttl > 0 && ttl <= 60_000, `${key} has a TTL (${ttl})`);
  }
  assert.equal(await workerPresenceSeen(kvs), true);
  assert.equal((await readPoolStatus(kvs)).queues[0].workers.running, 1);
  assert.deepEqual(Object.keys(await readStageProgress(kvs, [PR_ID])), [PR_ID]);
  await pool.close();
  await presence.release();
  assert.equal(await workerPresenceSeen(kvs), false);
});

test("[kvs] a job announcement wakes a listener on another connection", async (t) => {
  const submitter = await openKvs(t);
  const worker = await openKvs(t);
  const wake = await listenForJobWake(worker);
  t.after(() => wake.close());
  await new Promise((resolve) => setTimeout(resolve, 100));
  const woken = wake.next();
  assert.equal(await announceJobQueued(submitter, { lane: "fast" }), true);
  await Promise.race([woken, new Promise((_, reject) => setTimeout(() => reject(new Error("no wake")), 3_000))]);
});

test("[kvs] a PR change from the worker reaches the server's event stream", async (t) => {
  const worker = await openKvs(t);
  const serverSide = await openKvs(t);
  const events = [];
  const stop = await relayPrChanges(serverSide, {
    load: async (id) => ({ id, repository: "r", number: 1, status: "open", checkStatus: "pending", updatedAt: "t" }),
    publish: (event) => events.push(event),
  });
  t.after(stop);
  await new Promise((resolve) => setTimeout(resolve, 100));
  await announcePrChanged(worker, PR_ID);
  await waitFor(() => events.length > 0, 3_000);
  assert.equal(events[0].pullRequestId, PR_ID);
});

test("[kvs] the server prefix cannot be replaced by an arbitrary prefix", async () => {
  await assert.rejects(
    () => openRevisorKvs({ target: new KvsTarget(keys.url), prefix: "concordia:", log: () => {} }),
    /must be 'revisor:' or a test prefix/,
  );
});
