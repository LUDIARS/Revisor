import assert from "node:assert/strict";
import test from "node:test";
import { drainReviewJobs } from "../src/review-job-scheduler.mjs";

test("rejects a reservation larger than two slots", async () => {
  await assert.rejects(() => drainReviewJobs({
    jobs: { state: () => ({ jobs: [] }), claimNext: async () => null },
    concurrency: 4,
    reservation: 3,
    run: async () => {},
  }), /1 or 2/);
});

test("holds persisted fast jobs when no fast-lane slot is configured", async () => {
  const queued = [{ id: "fast-legacy", status: "queued", reviewLane: "fast" }];
  let claimed = false;
  const result = await drainReviewJobs({
    jobs: {
      state: () => ({ jobs: queued }),
      claimNext: async () => { claimed = true; return queued.shift() ?? null; },
    },
    concurrency: 1,
    reservation: 0,
    run: async () => {},
  });
  assert.deepEqual(result, { ran: 0, heldFast: 1 });
  assert.equal(claimed, false);
});

test("a fast job arriving during standard work enters the reserved orchestration slot", async () => {
  const queued = [{ id: "standard-1", status: "queued", reviewLane: "standard" }];
  const started = [];
  let finishNormal;
  const normalDone = new Promise((resolve) => { finishNormal = resolve; });
  let finishFast;
  const fastDone = new Promise((resolve) => { finishFast = resolve; });
  const jobs = {
    state: () => ({ jobs: queued.map((job) => ({ ...job })) }),
    async claimNext({ reviewLane }) {
      const index = queued.findIndex((job) => job.status === "queued" && job.reviewLane === reviewLane);
      if (index < 0) return null;
      const [job] = queued.splice(index, 1);
      return job;
    },
  };
  const draining = drainReviewJobs({
    jobs,
    concurrency: 2,
    reservation: 1,
    queueCheckIntervalMs: 1,
    run: async (job) => {
      started.push(job.id);
      await (job.reviewLane === "fast" ? fastDone : normalDone);
    },
  });
  await new Promise((resolve) => setTimeout(resolve, 0));
  queued.push({ id: "fast-1", status: "queued", reviewLane: "fast" });
  await new Promise((resolve) => setTimeout(resolve, 10));
  assert.deepEqual(started, ["standard-1", "fast-1"]);
  finishFast();
  finishNormal();
  assert.deepEqual(await draining, { ran: 2 });
});

// 旧 in-process キューが持っていた同時実行の上限は、いまは drain 側の責務になっている。
test("never runs more reviews at once than the configured concurrency", async () => {
  const queued = [
    { id: "fast-1", status: "queued", reviewLane: "fast" },
    ...["job-1", "job-2", "job-3"].map((id) =>
      ({ id, status: "queued", reviewLane: "standard" })),
  ];
  let running = 0;
  let maximum = 0;
  const releases = [];
  const jobs = {
    state: () => ({ jobs: queued.map((job) => ({ ...job })) }),
    async claimNext({ reviewLane }) {
      const index = queued.findIndex((job) =>
        job.status === "queued" && job.reviewLane === reviewLane);
      if (index < 0) return null;
      const [job] = queued.splice(index, 1);
      return job;
    },
  };
  const draining = drainReviewJobs({
    jobs,
    concurrency: 3,
    reservation: 1,
    queueCheckIntervalMs: 1,
    run: async () => {
      running += 1;
      maximum = Math.max(maximum, running);
      await new Promise((resolve) => releases.push(resolve));
      running -= 1;
    },
  });
  while (releases.length < 3) await new Promise((resolve) => setTimeout(resolve, 1));
  assert.equal(maximum, 3);
  assert.equal(queued.length, 1, "the fourth job waits for a free slot");
  releases.splice(0).forEach((release) => release());
  while (releases.length < 1) await new Promise((resolve) => setTimeout(resolve, 1));
  releases.splice(0).forEach((release) => release());
  assert.deepEqual(await draining, { ran: 4 });
  assert.equal(maximum, 3);
});

// --- キュー確認・取り出しの失敗 (SPEC-DAEMONLESS-QUEUE-READ-BACKOFF) ---

const PR_BODY_MARKER = "PR-BODY-MUST-NOT-BE-LOGGED";

function nomem() {
  return Object.assign(new Error(`out of memory while reading ${PR_BODY_MARKER}`), {
    code: "ERR_SQLITE_ERROR",
    errcode: 7,
    errstr: "out of memory",
  });
}

// 負荷の高い審査環境でも固定の待ち時間に頼らないよう、条件が成り立つまで待つ。
async function waitUntil(predicate, timeoutMs = 5_000) {
  const deadline = Date.now() + timeoutMs;
  while (!predicate()) {
    if (Date.now() > deadline) throw new Error("condition was not met in time");
    await new Promise((resolve) => setTimeout(resolve, 1));
  }
}

function deferred() {
  let resolve;
  const promise = new Promise((done) => { resolve = done; });
  return { promise, resolve };
}

// 待ちは記録だけして、実時間はほとんど使わない。
function recordingSleep(slept) {
  return (milliseconds) => {
    slept.push(milliseconds);
    return new Promise((resolve) => setImmediate(resolve));
  };
}

function queueOf(entries) {
  return {
    entries,
    state() { return { jobs: entries.map((job) => ({ ...job })) }; },
    async claimNext({ reviewLane }) {
      const index = entries.findIndex((job) => job.status === "queued" && job.reviewLane === reviewLane);
      return index < 0 ? null : entries.splice(index, 1)[0];
    },
  };
}

test("a failing queue check backs off and keeps the running review alive", async () => {
  const queue = queueOf([
    { id: "job-1", status: "queued", reviewLane: "standard", request: { body: PR_BODY_MARKER } },
    { id: "job-2", status: "queued", reviewLane: "standard" },
  ]);
  const realState = queue.state.bind(queue);
  let stateCalls = 0;
  let failuresLeft = 0;
  queue.state = () => {
    stateCalls += 1;
    // 1 件目を取った直後から 2 回だけ NOMEM を返す。
    if (stateCalls === 2) failuresLeft = 2;
    if (failuresLeft > 0) { failuresLeft -= 1; throw nomem(); }
    return realState();
  };
  const events = [];
  const slept = [];
  const finished = [];
  const firstReview = deferred();
  const draining = drainReviewJobs({
    jobs: queue,
    concurrency: 1,
    reservation: 0,
    queueCheckIntervalMs: 1,
    sleep: recordingSleep(slept),
    clock: () => 0,
    logEvent: (event, detail, options) => events.push({ event, detail, options }),
    run: async (job) => {
      if (job.id === "job-1") await firstReview.promise;
      finished.push(job.id);
    },
  });
  await waitUntil(() => events.some((entry) => entry.event === "review_queue_read_recovered"));
  firstReview.resolve();
  assert.deepEqual(await draining, { ran: 2 });
  assert.deepEqual(finished, ["job-1", "job-2"]);
  const failed = events.filter((entry) => entry.event === "review_queue_read_failed");
  assert.deepEqual(failed.map((entry) => entry.detail), [
    {
      operation: "state", errorName: "Error", errorCode: "ERR_SQLITE_ERROR", sqliteCode: 7,
      sqliteError: "out of memory", consecutiveFailures: 1, elapsedMs: 0, activeReviews: 1,
      nextRetryMs: 250,
    },
    {
      operation: "state", errorName: "Error", errorCode: "ERR_SQLITE_ERROR", sqliteCode: 7,
      sqliteError: "out of memory", consecutiveFailures: 2, elapsedMs: 0, activeReviews: 1,
      nextRetryMs: 500,
    },
  ]);
  assert.ok(failed.every((entry) => entry.options.level === "warn"));
  assert.ok(slept.includes(250) && slept.includes(500));
  assert.deepEqual(
    events.find((entry) => entry.event === "review_queue_read_recovered")?.detail,
    { consecutiveFailures: 2, elapsedMs: 0 },
  );
  assert.doesNotMatch(JSON.stringify(events), new RegExp(PR_BODY_MARKER));
});

test("a failing claim is retried and the job is still claimed", async () => {
  const queue = queueOf([{ id: "job-1", status: "queued", reviewLane: "standard" }]);
  const realClaim = queue.claimNext.bind(queue);
  let claimFailures = 1;
  queue.claimNext = async (options) => {
    if (claimFailures > 0) { claimFailures -= 1; throw nomem(); }
    return realClaim(options);
  };
  const events = [];
  const ranJobs = [];
  const result = await drainReviewJobs({
    jobs: queue,
    concurrency: 1,
    reservation: 0,
    sleep: recordingSleep([]),
    logEvent: (event, detail) => events.push({ event, detail }),
    run: async (job) => { ranJobs.push(job.id); },
  });
  assert.deepEqual(result, { ran: 1 });
  assert.deepEqual(ranJobs, ["job-1"]);
  assert.equal(events[0].event, "review_queue_read_failed");
  assert.equal(events[0].detail.operation, "claimNext");
});

test("giving up waits for running reviews to finish before rejecting", async () => {
  const queue = queueOf([{ id: "job-1", status: "queued", reviewLane: "standard" }]);
  const realState = queue.state.bind(queue);
  let stateCalls = 0;
  queue.state = () => {
    stateCalls += 1;
    if (stateCalls > 1) throw nomem();
    return realState();
  };
  const events = [];
  const review = deferred();
  let reviewFinished = false;
  let settled = false;
  const draining = drainReviewJobs({
    jobs: queue,
    concurrency: 1,
    reservation: 0,
    queueReadPolicy: { maxConsecutiveFailures: 3 },
    sleep: recordingSleep([]),
    logEvent: (event, detail, options) => events.push({ event, detail, options }),
    run: async () => {
      await review.promise;
      reviewFinished = true;
    },
  }).finally(() => { settled = true; });
  await waitUntil(() => events.some((entry) => entry.event === "review_queue_read_gave_up"));
  await new Promise((resolve) => setTimeout(resolve, 5));
  // 諦めは決まっているが、走っている審査が終わるまで drain は戻らない。
  assert.ok(events.some((entry) => entry.event === "review_queue_read_gave_up"));
  assert.equal(settled, false);
  review.resolve();
  await assert.rejects(draining, (error) => {
    assert.equal(error.name, "QueueReadUnavailableError");
    assert.equal(error.operation, "state");
    assert.equal(error.consecutiveFailures, 3);
    assert.equal(error.cause.errstr, "out of memory");
    return true;
  });
  assert.equal(reviewFinished, true);
  const gaveUp = events.find((entry) => entry.event === "review_queue_read_gave_up");
  assert.equal(gaveUp.options.level, "error");
  assert.equal(gaveUp.detail.activeReviews, 1);
  assert.doesNotMatch(JSON.stringify(events), new RegExp(PR_BODY_MARKER));
});

test("giving up by elapsed time also rejects when nothing is running", async () => {
  let now = 0;
  const result = drainReviewJobs({
    jobs: { state() { throw nomem(); }, async claimNext() { return null; } },
    concurrency: 1,
    reservation: 0,
    queueReadPolicy: { maxFailureDurationMs: 1_000, maxConsecutiveFailures: 1_000 },
    clock: () => now,
    sleep: (milliseconds) => { now += milliseconds; return Promise.resolve(); },
    logEvent: () => {},
    run: async () => {},
  });
  await assert.rejects(result, (error) => {
    assert.equal(error.name, "QueueReadUnavailableError");
    assert.ok(error.elapsedMs >= 1_000);
    return true;
  });
});

test("one failing review does not abort the other running reviews", async () => {
  const queue = queueOf([
    { id: "fails", status: "queued", reviewLane: "standard" },
    { id: "slow", status: "queued", reviewLane: "standard" },
  ]);
  const slow = deferred();
  let slowFinished = false;
  let settled = false;
  const draining = drainReviewJobs({
    jobs: queue,
    concurrency: 3,
    reservation: 1,
    queueCheckIntervalMs: 1,
    run: async (job) => {
      if (job.id === "fails") throw new Error("runner broke");
      await slow.promise;
      slowFinished = true;
    },
  }).finally(() => { settled = true; });
  await new Promise((resolve) => setTimeout(resolve, 5));
  assert.equal(settled, false);
  slow.resolve();
  await assert.rejects(draining, /runner broke/);
  assert.equal(slowFinished, true);
});

test("with the KVS wake signal the drain waits 30 s between checks and claims at once on a wake", async () => {
  const queued = [{ id: "standard-1", status: "queued", reviewLane: "standard" }];
  const started = [];
  const pauses = [];
  let finishFirst;
  const firstDone = new Promise((resolve) => { finishFirst = resolve; });
  let wakeNow;
  const wake = {
    listening: () => true,
    next: () => new Promise((resolve) => { wakeNow = resolve; }),
  };
  const drained = drainReviewJobs({
    jobs: {
      state: () => ({ jobs: queued.map((job) => ({ ...job })) }),
      async claimNext({ reviewLane }) {
        const index = queued.findIndex((job) => job.reviewLane === reviewLane);
        return index < 0 ? null : queued.splice(index, 1)[0];
      },
    },
    concurrency: 3,
    reservation: 1,
    wake,
    // 時計は進めない。 間隔だけを記録する (合図が無ければ 30 秒待ったままになる)。
    sleep: (ms) => { pauses.push(ms); return new Promise(() => {}); },
    run: async (job) => {
      started.push(job.id);
      if (job.id === "standard-1") await firstDone;
    },
  });
  await new Promise((resolve) => setImmediate(resolve));
  assert.deepEqual(started, ["standard-1"]);
  assert.deepEqual(pauses, [30_000]);
  queued.push({ id: "standard-2", status: "queued", reviewLane: "standard" });
  wakeNow();
  await new Promise((resolve) => setImmediate(resolve));
  assert.deepEqual(started, ["standard-1", "standard-2"]);
  finishFirst();
  assert.deepEqual(await drained, { ran: 2 });
});

test("without a listening wake signal the drain keeps the short check interval", async () => {
  const pauses = [];
  let finish;
  const done = new Promise((resolve) => { finish = resolve; });
  const queued = [{ id: "standard-1", status: "queued", reviewLane: "standard" }];
  const drained = drainReviewJobs({
    jobs: {
      state: () => ({ jobs: queued.map((job) => ({ ...job })) }),
      claimNext: async () => queued.shift() ?? null,
    },
    concurrency: 1,
    reservation: 0,
    wake: { listening: () => false, next: () => new Promise(() => {}) },
    sleep: (ms) => { pauses.push(ms); return new Promise(() => {}); },
    run: async () => { await done; },
  });
  await new Promise((resolve) => setImmediate(resolve));
  assert.deepEqual(pauses, [250]);
  finish();
  assert.deepEqual(await drained, { ran: 1 });
});
