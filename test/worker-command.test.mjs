import assert from "node:assert/strict";
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { runReviewWorker } from "../src/worker-command.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

test("a job submitted during the final sweep is drained without another wake", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-worker-exit-"));
  const queued = [];
  const completed = [];
  const settled = [];
  let sweepCount = 0;
  let readyCount = 0;
  let closed = false;
  let runnerOptions;
  const reconciled = [];
  const job = {
    id: "job-late",
    status: "queued",
    reviewLane: "standard",
    request: { localPrId: "pr-1", headSha: "a".repeat(40), reviewLane: "standard" },
  };
  const context = {
    settings: { workerCount: 1, fastLaneSlots: 0 },
    jobs: {
      path: join(directory, "jobs.json"),
      async reclaimAbandoned() { return { requeued: [], exhausted: [] }; },
      async claimNext({ reviewLane }) {
        const index = queued.findIndex((entry) => entry.reviewLane === reviewLane);
        return index < 0 ? null : queued.splice(index, 1)[0];
      },
      async settle(id, outcome) { settled.push({ id, ...outcome }); },
      state() { return { queued: queued.length, jobs: queued.map((entry) => ({ ...entry })) }; },
    },
    reporter: {
      async running() {},
      async completed(entry) { completed.push(entry); },
      async failed() {},
      async narrativeReconciled(id, narrative) { reconciled.push({ id, ...narrative }); },
    },
    localPrService: {
      async recoverInterruptedReviews() {
        return { scanned: 0, recovered: [], failed: [] };
      },
      async sweepAutoMerge() {
        sweepCount += 1;
        if (sweepCount === 1) queued.push(job);
        return { attempted: 0, merged: 0, failed: 0 };
      },
    },
  };
  try {
    const outcome = await runReviewWorker({
      createContext: () => context,
      createStageWorkers: () => ({
        state() { return { queues: [] }; },
        async run(work) { return work(); },
        async close() { closed = true; },
      }),
      createRunner: (options) => {
        runnerOptions = options;
        return async () => ({ conclusion: "success" });
      },
      signalReady: () => { readyCount += 1; },
    });
    assert.deepEqual(outcome, { ran: 1, skipped: false });
    assert.equal(readyCount, 1);
    assert.equal(sweepCount, 2);
    assert.equal(closed, true);
    assert.equal(completed.length, 1);
    assert.deepEqual(settled, [{ id: "job-late", status: "completed" }]);
    await runnerOptions.onNarrativeReconciled({
      localPrId: "pr-1",
      headSha: job.request.headSha,
      title: null,
      body: "本文\n\n## 解説\n説明",
    });
    assert.deepEqual(reconciled, [{
      id: "pr-1",
      headSha: job.request.headSha,
      title: null,
      body: "本文\n\n## 解説\n説明",
    }]);
  } finally {
    removeFixture(directory);
  }
});

test("recovers interrupted local PR reviews when the worker starts", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-worker-recovery-"));
  const messages = [];
  let recoveries = 0;
  const context = {
    settings: { workerCount: 1, fastLaneSlots: 0 },
    jobs: {
      path: join(directory, "jobs.json"),
      async reclaimAbandoned() { return { requeued: [], exhausted: [] }; },
      async claimNext() { return null; },
      state() { return { queued: 0, jobs: [] }; },
    },
    reporter: { async failed() {} },
    localPrService: {
      async recoverInterruptedReviews() {
        recoveries += 1;
        return { scanned: 2, recovered: [{ id: "pr-1" }], failed: [{ id: "pr-2" }] };
      },
      async sweepAutoMerge() { return { attempted: 0, merged: 0, failed: 0 }; },
    },
  };
  try {
    await runReviewWorker({
      createContext: () => context,
      createStageWorkers: () => ({ state() { return { queues: [] }; }, async close() {} }),
      createRunner: () => async () => ({}),
      log: (message) => messages.push(message),
    });
    assert.equal(recoveries, 1);
    assert.ok(messages.includes("Revisor worker recovered interrupted reviews: recovered=1 failed=1"));
  } finally {
    removeFixture(directory);
  }
});

// 2026-12 の障害: jobs.state() が NOMEM を投げ、finally で段階プールが閉じて
// 走っていた審査が「PR review worker pool closed.」で落ちた。
test("a queue check that keeps failing closes the stage pool only after the running review ends", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-worker-queue-failure-"));
  const queued = [{
    id: "job-running",
    status: "queued",
    reviewLane: "standard",
    request: { localPrId: "pr-1", headSha: "b".repeat(40), reviewLane: "standard" },
  }];
  let stateCalls = 0;
  let closedWhileRunning = null;
  let reviewRunning = false;
  let releaseReview;
  const reviewGate = new Promise((resolve) => { releaseReview = resolve; });
  const settled = [];
  const events = [];
  const context = {
    settings: { workerCount: 1, fastLaneSlots: 0 },
    jobs: {
      path: join(directory, "jobs.json"),
      async reclaimAbandoned() { return { requeued: [], exhausted: [] }; },
      async claimNext() { return queued.shift() ?? null; },
      async settle(id, outcome) { settled.push({ id, ...outcome }); },
      state() {
        stateCalls += 1;
        if (stateCalls > 1) {
          throw Object.assign(new Error("out of memory"), {
            code: "ERR_SQLITE_ERROR", errcode: 7, errstr: "out of memory",
          });
        }
        return { queued: queued.length, jobs: queued.map((entry) => ({ ...entry })) };
      },
    },
    reporter: { async running() {}, async completed() {}, async failed() {} },
    localPrService: {
      async recoverInterruptedReviews() { return { scanned: 0, recovered: [], failed: [] }; },
      async sweepAutoMerge() { return { attempted: 0, merged: 0, failed: 0 }; },
    },
  };
  try {
    const working = runReviewWorker({
      createContext: () => context,
      createStageWorkers: () => ({
        state() { return { queues: [] }; },
        async run(work) { return work(); },
        async close() { closedWhileRunning = reviewRunning; },
      }),
      createRunner: () => async () => {
        reviewRunning = true;
        await reviewGate;
        reviewRunning = false;
        return { conclusion: "success" };
      },
      signalReady: () => {},
      log: () => {},
      logEvent: (event) => events.push(event),
      queueReadPolicy: { initialDelayMs: 1, maxDelayMs: 1, maxConsecutiveFailures: 3 },
    });
    const deadline = Date.now() + 5_000;
    while (!events.includes("review_queue_read_gave_up")) {
      assert.ok(Date.now() < deadline, "the worker did not give up in time");
      await new Promise((resolve) => setTimeout(resolve, 1));
    }
    assert.equal(closedWhileRunning, null);
    releaseReview();
    await assert.rejects(working, { name: "QueueReadUnavailableError" });
    assert.equal(closedWhileRunning, false);
    assert.deepEqual(settled, [{ id: "job-running", status: "completed" }]);
  } finally {
    removeFixture(directory);
  }
});

test("with the KVS the worker holds a presence, publishes progress and PR changes, and cleans up", async () => {
  const { createKvsPort } = await import("../src/kvs/kvs-port.mjs");
  const { createRevisorKvs } = await import("../src/kvs/revisor-kvs.mjs");
  const { fakeClient, FakeKvsServer, fakeSubscriber, recordingLog } = await import("./helpers/fake-kvs.mjs");
  const directory = mkdtempSync(join(tmpdir(), "revisor-worker-kvs-"));
  const server = new FakeKvsServer();
  let kvsClosed = false;
  const kvs = createRevisorKvs({
    port: createKvsPort({ client: fakeClient(server), subscriber: fakeSubscriber(server) }),
    close: async () => { kvsClosed = true; },
    log: recordingLog(),
  });
  kvs.connectionStatus("client", "ready");
  const pullRequestId = "0b5c6c1e-3f0e-4c55-9d7a-2a0f2b8f4e11";
  const queued = [{
    id: "job-1",
    status: "queued",
    reviewLane: "standard",
    request: { localPrId: pullRequestId, headSha: "c".repeat(40), reviewLane: "standard" },
  }];
  let contextOptions;
  let presenceDuringReview = null;
  let runnerOptions;
  const context = {
    settings: { workerCount: 1, fastLaneSlots: 0 },
    jobs: {
      path: join(directory, "jobs.json"),
      async reclaimAbandoned() { return { requeued: [], exhausted: [] }; },
      async claimNext() { return queued.shift() ?? null; },
      async settle() {},
      state() { return { queued: queued.length, jobs: queued.map((entry) => ({ ...entry })) }; },
    },
    reporter: {
      async running() {},
      async completed() {},
      async failed() {},
      async reviewStageStarted() {},
    },
    localPrService: {
      async recoverInterruptedReviews() { return { scanned: 0, recovered: [], failed: [] }; },
      async sweepAutoMerge() { return { attempted: 0, merged: 0, failed: 0 }; },
    },
  };
  try {
    const outcome = await runReviewWorker({
      openKvs: async () => kvs,
      createContext: (options) => { contextOptions = options; return context; },
      createStageWorkers: ({ onStateChange }) => ({
        state() { return { queues: [{ id: "review", workers: { configured: 1, idle: 1, running: 0 }, queued: [] }] }; },
        async run(work) { onStateChange(this.state()); return work(); },
        async close() {},
      }),
      createRunner: (options) => {
        runnerOptions = options;
        return async () => {
          presenceDuringReview = server.value("revisor:worker:presence");
          await options.onReviewStageStarted({ localPrId: pullRequestId, stage: "review", jobId: "job-1" });
          contextOptions.onEvent({ type: "pull_request.updated", pullRequestId });
          await new Promise((resolve) => setImmediate(resolve));
          return { conclusion: "success" };
        };
      },
      signalReady: () => {},
    });
    assert.deepEqual(outcome, { ran: 1, skipped: false });
    assert.equal(contextOptions.kvs, kvs, "the queue in the worker's context uses the same KVS");
    assert.match(presenceDuringReview ?? "", /^[0-9a-f]{32}$/);
    assert.equal(server.value("revisor:worker:presence"), null, "the presence is removed when the worker ends");
    assert.equal(server.value("revisor:worker:pool"), null, "the pool status is removed when the worker ends");
    assert.deepEqual(server.hgetall(`revisor:review:progress:${pullRequestId}`).stage, "review");
    const channels = server.published.map((entry) => entry.channel);
    assert.ok(channels.includes("revisor:pr:changed"));
    assert.ok(channels.includes("revisor:work:changed"));
    assert.equal(typeof runnerOptions.onReviewCiStarted, "function");
    assert.equal(kvsClosed, true);
  } finally {
    removeFixture(directory);
  }
});
