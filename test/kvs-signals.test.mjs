import assert from "node:assert/strict";
import test from "node:test";
import { announceJobQueued, listenForJobWake } from "../src/kvs/job-wake.mjs";
import { createKvsPort } from "../src/kvs/kvs-port.mjs";
import { announcePrChanged, relayPrChanges } from "../src/kvs/pr-change-feed.mjs";
import {
  createPoolStatusPublisher,
  poolStatusFields,
  readPoolStatus,
  readStageProgress,
  recordStageProgress,
} from "../src/kvs/review-pool-status.mjs";
import { createRevisorKvs, NO_KVS, openRevisorKvs } from "../src/kvs/revisor-kvs.mjs";
import { holdWorkerPresence, workerPresenceSeen } from "../src/kvs/worker-presence-key.mjs";
import { KvsTarget } from "../src/kvs/kvs-target.mjs";
import { createReviewWorkView } from "../src/review-work-state.mjs";
import { fakeClient, FakeKvsServer, fakeSubscriber, recordingLog, settle } from "./helpers/fake-kvs.mjs";

// KVS の合図・presence・進捗・UI への通知 (spec/feature/kvs-signals.md)。 KVS は偽の実装を注入する。

const PR_ID = "0b5c6c1e-3f0e-4c55-9d7a-2a0f2b8f4e11";
const OTHER_PR_ID = "6f1d2c3b-4a59-4e8d-8c7b-1a2b3c4d5e6f";

function kvsOn(server, { origin, log = recordingLog() } = {}) {
  const port = createKvsPort({ client: fakeClient(server), subscriber: fakeSubscriber(server) });
  const kvs = createRevisorKvs({ port, log, ...(origin ? { origin } : {}) });
  kvs.connectionStatus("client", "ready");
  kvs.connectionStatus("subscriber", "ready");
  return { kvs, log };
}

function manualTimers() {
  const timers = [];
  return {
    timers,
    setInterval: (fn, ms) => { const timer = { fn, ms, repeat: true }; timers.push(timer); return timer; },
    clearInterval: (timer) => { timer.cleared = true; },
    setTimeout: (fn, ms) => { const timer = { fn, ms }; timers.push(timer); return timer; },
    clearTimeout: (timer) => { timer.cleared = true; },
    run(ms) {
      for (const timer of [...timers]) if (!timer.cleared && timer.ms === ms) timer.fn();
    },
  };
}

test("a queued job wakes a listening worker at once", async () => {
  const server = new FakeKvsServer();
  const { kvs: submitter } = kvsOn(server);
  const { kvs: worker } = kvsOn(server);
  const wake = await listenForJobWake(worker);
  assert.equal(wake.listening(), true);
  await settle();
  const woken = wake.next().then(() => "woken");
  assert.equal(await announceJobQueued(submitter, { lane: "fast" }), true);
  assert.equal(await Promise.race([woken, new Promise((resolve) => setTimeout(() => resolve("late"), 200))]), "woken");
  assert.deepEqual(JSON.parse(server.published[0].message), { origin: submitter.origin, lane: "fast" });
  wake.close();
});

test("without the KVS nothing is announced and the worker is told it is not listening", async () => {
  assert.equal(await announceJobQueued(NO_KVS, { lane: "standard" }), false);
  const wake = await listenForJobWake(NO_KVS);
  assert.equal(wake.listening(), false);
});

test("when the KVS is down the announcement fails quietly and the loss is logged once", async () => {
  const server = new FakeKvsServer();
  const { kvs, log } = kvsOn(server);
  server.down = true;
  assert.equal(await announceJobQueued(kvs, { lane: "standard" }), false);
  assert.equal(await announcePrChanged(kvs, PR_ID), false);
  assert.deepEqual(log.entries.map((entry) => entry.event), ["kvs_unavailable"]);
  server.down = false;
  assert.equal(await announceJobQueued(kvs, {}), true);
  assert.deepEqual(log.entries.map((entry) => entry.event), ["kvs_unavailable", "kvs_restored"]);
});

test("a write refused by the allow list is logged as an error and never thrown", async () => {
  const server = new FakeKvsServer();
  const { kvs, log } = kvsOn(server);
  const result = await kvs.call("bad", (port) => port.publish("prChanged", { pullRequestId: PR_ID, origin: kvs.origin, title: "x" }), "fallback");
  assert.equal(result, "fallback");
  assert.equal(log.entries[0].event, "kvs_write_rejected");
  assert.equal(log.entries[0].level, "error");
  assert.deepEqual(server.published, []);
});

test("the worker presence is placed with NX, renewed and removed only by its holder", async () => {
  let now = 0;
  const server = new FakeKvsServer({ clock: () => now });
  const { kvs } = kvsOn(server);
  const timers = manualTimers();
  const held = await holdWorkerPresence(kvs, { token: "a".repeat(32), ...timers });
  assert.equal(server.keys()["revisor:worker:presence"], 30_000);
  assert.equal(await workerPresenceSeen(kvs), true);
  now = 25_000;
  timers.run(10_000);
  await settle();
  assert.equal(server.keys()["revisor:worker:presence"], 30_000, "renewing puts the 30 s TTL back");
  // 印が消えていたら (KVS の再起動など) 置き直す。
  server.del("revisor:worker:presence");
  timers.run(10_000);
  await settle();
  assert.equal(server.value("revisor:worker:presence"), "a".repeat(32));
  // 別の印に替わっていたら消さない。
  server.set("revisor:worker:presence", "b".repeat(32), "PX", 30_000);
  await held.release();
  assert.equal(server.value("revisor:worker:presence"), "b".repeat(32));
  assert.ok(timers.timers.every((timer) => timer.cleared));
});

test("a crashed worker's presence expires by itself", async () => {
  let now = 0;
  const server = new FakeKvsServer({ clock: () => now });
  const { kvs } = kvsOn(server);
  await holdWorkerPresence(kvs, { ...manualTimers() });
  now = 30_001;
  assert.equal(await workerPresenceSeen(kvs), false);
});

test("presence is unknown (null) without the KVS or while it is down", async () => {
  assert.equal(await workerPresenceSeen(NO_KVS), null);
  const server = new FakeKvsServer();
  const { kvs } = kvsOn(server);
  server.down = true;
  assert.equal(await workerPresenceSeen(kvs), null);
});

test("the pool status keeps only stage ids, counts and the time", () => {
  const fields = poolStatusFields({
    queues: [
      { id: "review", label: "モデルレビュー", workers: { configured: 2, fastLaneReserved: 1, idle: 1, running: 1 },
        queued: [{ repository: "LUDIARS/Product", number: 4 }], running: [{ repository: "LUDIARS/Product" }] },
      { id: "unknown", workers: { configured: 1 } },
    ],
  }, "2026-12-09T00:00:00.000Z");
  assert.deepEqual(fields, {
    updatedAt: "2026-12-09T00:00:00.000Z",
    "review.configured": 2,
    "review.fastLaneReserved": 1,
    "review.idle": 1,
    "review.running": 1,
    "review.queued": 1,
  });
});

test("the pool publisher writes the hash with a TTL and announces changes at most once a second", async () => {
  let clock = 10_000;
  const server = new FakeKvsServer({ clock: () => clock });
  const { kvs: worker } = kvsOn(server);
  const { kvs: serverSide } = kvsOn(server);
  const timers = manualTimers();
  const publisher = createPoolStatusPublisher(worker, {
    now: () => "2026-12-09T00:00:00.000Z", clock: () => clock, ...timers,
  });
  const state = { queues: [{ id: "tests", workers: { configured: 1, idle: 0, running: 1 }, queued: [] }] };
  publisher.update(state);
  publisher.update(state);
  await settle();
  assert.equal(server.keys()["revisor:worker:pool"], 60_000);
  const announcements = timers.timers.filter((timer) => timer.repeat !== true);
  assert.equal(announcements.length, 1, "a burst of changes makes one announcement");
  announcements[0].fn();
  await settle();
  assert.equal(server.published.filter((entry) => entry.channel === "revisor:work:changed").length, 1);
  const read = await readPoolStatus(serverSide, { labels: { tests: "登録テスト" } });
  assert.deepEqual(read.queues, [{
    id: "tests", label: "登録テスト",
    workers: { configured: 1, fastLaneReserved: 0, idle: 0, running: 1 },
    queuedCount: 0, queued: [], running: [],
  }]);
  await publisher.close();
  assert.equal(server.keys()["revisor:worker:pool"], undefined);
});

test("stage progress is written per PR id and read back for running jobs", async () => {
  const server = new FakeKvsServer();
  const { kvs } = kvsOn(server);
  assert.equal(await recordStageProgress(kvs, { pullRequestId: PR_ID, stage: "review", phase: "started", at: "2026-12-09T00:00:00.000Z" }), true);
  // UUID でない id・知らない段階は KVS に出さない。
  assert.equal(await recordStageProgress(kvs, { pullRequestId: "pr-1", stage: "review", phase: "started", at: "2026-12-09T00:00:00.000Z" }), false);
  assert.equal(await recordStageProgress(kvs, { pullRequestId: PR_ID, stage: "bodies", phase: "started", at: "2026-12-09T00:00:00.000Z" }), false);
  assert.equal(server.keys()[`revisor:review:progress:${PR_ID}`], 60_000);
  assert.deepEqual(await readStageProgress(kvs, [PR_ID, OTHER_PR_ID, "pr-1"]), {
    [PR_ID]: { stage: "review", phase: "started", at: "2026-12-09T00:00:00.000Z" },
  });
});

test("the server relays a worker's PR change from the state DB and ignores its own", async () => {
  const server = new FakeKvsServer();
  const { kvs: worker } = kvsOn(server);
  const { kvs: serverSide } = kvsOn(server);
  const published = [];
  const loads = [];
  const stop = await relayPrChanges(serverSide, {
    load: async (id) => {
      loads.push(id);
      return { id, repository: "LUDIARS/Product", number: 7, status: "open", checkStatus: "test_ok", updatedAt: "t", body: "body text" };
    },
    publish: (event) => published.push(event),
  });
  await settle();
  await announcePrChanged(worker, PR_ID);
  await announcePrChanged(serverSide, OTHER_PR_ID);
  await worker.call("work", (port) => port.publish("workChanged", { origin: worker.origin }));
  await settle();
  await settle();
  assert.deepEqual(loads, [PR_ID]);
  assert.deepEqual(published, [
    { type: "pull_request.updated", pullRequestId: PR_ID, repository: "LUDIARS/Product", number: 7,
      status: "open", checkStatus: "test_ok", updatedAt: "t" },
    { type: "review_work.updated" },
  ]);
  // KVS の中身は PR の id と印だけ。
  assert.deepEqual(Object.keys(JSON.parse(server.published[0].message)).sort(), ["origin", "pullRequestId"]);
  stop();
});

test("the review work view prefers the local state file and falls back to the KVS counts", async () => {
  const server = new FakeKvsServer();
  const { kvs } = kvsOn(server);
  const localDetail = { queues: [{ id: "review", workers: { configured: 1 }, queued: [], running: [] }] };
  let local = localDetail;
  const view = createReviewWorkView({ jobsPath: "unused", kvs, readLocal: () => local });
  assert.equal(await view.state(), localDetail);
  local = { queues: [] };
  assert.deepEqual(await view.state(), { queues: [] }, "no presence, no KVS counts");
  await kvs.call("presence", (port) => port.setString("workerPresence", null, "c".repeat(32), { ttlMs: 30_000 }));
  await kvs.call("pool", (port) => port.writeHash("workerPool", null, { updatedAt: "2026-12-09T00:00:00.000Z", "review.configured": 2, "review.running": 1 }, { ttlMs: 60_000 }));
  const fromKvs = await view.state();
  assert.equal(fromKvs.source, "kvs");
  assert.equal(fromKvs.queues[0].label, "モデルレビュー");
  assert.equal(fromKvs.queues[0].workers.running, 1);
  await recordStageProgress(kvs, { pullRequestId: PR_ID, stage: "tests", phase: "ci_started", at: "2026-12-09T00:00:00.000Z" });
  assert.deepEqual(await view.progress({ jobs: [
    { status: "running", localPrId: PR_ID },
    { status: "queued", localPrId: OTHER_PR_ID },
  ] }), { [PR_ID]: { stage: "tests", phase: "ci_started", at: "2026-12-09T00:00:00.000Z" } });
  const off = createReviewWorkView({ jobsPath: "unused", kvs: NO_KVS, readLocal: () => ({ queues: [] }) });
  assert.deepEqual(await off.progress({ jobs: [{ status: "running", localPrId: PR_ID }] }), {});
});

test("openRevisorKvs wires the connections and follows their status", async () => {
  const server = new FakeKvsServer();
  let reportStatus;
  let closed = false;
  const kvs = await openRevisorKvs({
    target: new KvsTarget("redis://revisor:pw@127.0.0.1:1"),
    connect: async (_target, { onStatus }) => {
      reportStatus = onStatus;
      onStatus("client", "ready");
      return { client: fakeClient(server), subscriber: fakeSubscriber(server), close: async () => { closed = true; } };
    },
    log: recordingLog(),
  });
  assert.equal(kvs.enabled, true);
  assert.equal(kvs.prefix, "revisor:");
  assert.equal(kvs.available(), true);
  assert.equal(kvs.listening(), false);
  reportStatus("subscriber", "ready");
  assert.equal(kvs.listening(), true);
  reportStatus("subscriber", "down");
  assert.equal(kvs.listening(), false);
  await kvs.close();
  assert.equal(closed, true);
});
