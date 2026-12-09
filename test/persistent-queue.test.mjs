import assert from "node:assert/strict";
import test from "node:test";
import { PersistentPrReviewQueue } from "../src/persistent-queue.mjs";

test("an existing queued job repairs state left before its jobId was recorded", async () => {
  const reported = [];
  const started = [];
  const job = { id: "job-1", status: "queued", request: { localPrId: "pr-1" } };
  const queue = new PersistentPrReviewQueue({
    jobs: {
      path: "jobs.json",
      async enqueue() { return { job, created: false }; },
    },
    reporter: { async queued(value) { reported.push(value); } },
    startWorker: async (options) => { started.push(options); },
  });
  assert.equal(await queue.submit(job.request), job);
  assert.deepEqual(reported, [job]);
  assert.equal(started.length, 1);
});

test("an existing running job is not projected back to queued", async () => {
  let reported = false;
  const job = { id: "job-1", status: "running", request: { localPrId: "pr-1" } };
  const queue = new PersistentPrReviewQueue({
    jobs: {
      path: "jobs.json",
      async enqueue() { return { job, created: false }; },
    },
    reporter: { async queued() { reported = true; } },
    startWorker: async () => {},
  });
  await queue.submit(job.request);
  assert.equal(reported, false);
});

test("a queued or promoted job is announced on the KVS before the worker is woken", async () => {
  const order = [];
  const published = [];
  const kvs = {
    enabled: true,
    origin: "0123456789abcdef",
    async call(_label, operation) {
      return operation({ publish: async (kind, message) => { order.push("announce"); published.push({ kind, message }); return 1; } });
    },
  };
  const queued = { id: "job-1", status: "queued", reviewLane: "standard", request: { localPrId: "pr-1" } };
  const running = { id: "job-2", status: "running", reviewLane: "standard", request: { localPrId: "pr-2" } };
  const promoted = { id: "job-1", status: "queued", reviewLane: "fast", request: { localPrId: "pr-1" } };
  let next = queued;
  const queue = new PersistentPrReviewQueue({
    jobs: {
      path: "jobs.json",
      async enqueue() { return { job: next, created: false }; },
      async promote() { return promoted; },
    },
    reporter: { async queued() {} },
    startWorker: async () => { order.push("wake"); },
    kvs,
  });
  await queue.submit(queued.request);
  next = running;
  await queue.submit(running.request);
  await queue.promote("pr-1");
  assert.deepEqual(order, ["announce", "wake", "wake", "announce", "wake"]);
  assert.deepEqual(published, [
    { kind: "jobsWake", message: { origin: kvs.origin, lane: "standard" } },
    { kind: "jobsWake", message: { origin: kvs.origin, lane: "fast" } },
  ]);
});
