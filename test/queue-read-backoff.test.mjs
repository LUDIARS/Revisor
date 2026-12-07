import assert from "node:assert/strict";
import test from "node:test";
import {
  DEFAULT_QUEUE_READ_POLICY,
  describeQueueReadError,
  QueueReadBackoff,
} from "../src/queue-read-backoff.mjs";

test("queue read backoff doubles from 250 ms and stops growing at 30 s", () => {
  const backoff = new QueueReadBackoff();
  const delays = Array.from({ length: 10 }, () => backoff.recordFailure(0).delayMs);
  assert.deepEqual(delays, [250, 500, 1_000, 2_000, 4_000, 8_000, 16_000, 30_000, 30_000, 30_000]);
});

test("queue read backoff gives up after the consecutive failure limit", () => {
  const backoff = new QueueReadBackoff({ maxConsecutiveFailures: 3 });
  assert.equal(backoff.recordFailure(0).exhausted, false);
  assert.equal(backoff.recordFailure(0).exhausted, false);
  const third = backoff.recordFailure(0);
  assert.equal(third.exhausted, true);
  assert.equal(third.consecutiveFailures, 3);
});

test("queue read backoff gives up once failures outlast the time limit", () => {
  const backoff = new QueueReadBackoff({ maxFailureDurationMs: 1_000 });
  assert.equal(backoff.recordFailure(5_000).exhausted, false);
  assert.equal(backoff.recordFailure(5_999).exhausted, false);
  const late = backoff.recordFailure(6_000);
  assert.equal(late.exhausted, true);
  assert.equal(late.elapsedMs, 1_000);
});

test("a successful read resets the failure count and the delay", () => {
  const backoff = new QueueReadBackoff();
  backoff.recordFailure(100);
  backoff.recordFailure(300);
  assert.deepEqual(backoff.recordSuccess(400), { consecutiveFailures: 2, elapsedMs: 300 });
  assert.equal(backoff.recordSuccess(500), null);
  assert.equal(backoff.consecutiveFailures, 0);
  assert.equal(backoff.recordFailure(600).delayMs, DEFAULT_QUEUE_READ_POLICY.initialDelayMs);
});

test("queue read policy rejects values that would never give up or never wait", () => {
  assert.throws(() => new QueueReadBackoff({ maxConsecutiveFailures: 0 }), /maxConsecutiveFailures/);
  assert.throws(() => new QueueReadBackoff({ maxConsecutiveFailures: 2.5 }), /integer/);
  assert.throws(() => new QueueReadBackoff({ initialDelayMs: -1 }), /initialDelayMs/);
  assert.throws(() => new QueueReadBackoff({ maxDelayMs: 10, initialDelayMs: 20 }), /maxDelayMs/);
  assert.throws(() => new QueueReadBackoff({ multiplier: 0.5 }), /multiplier/);
});

test("error description carries the kind of failure but never the message", () => {
  const error = Object.assign(new Error("UNIQUE constraint failed: secret PR body"), {
    code: "ERR_SQLITE_ERROR",
    errcode: 7,
    errstr: "out of memory",
  });
  const described = describeQueueReadError(error);
  assert.deepEqual(described, {
    errorName: "Error",
    errorCode: "ERR_SQLITE_ERROR",
    sqliteCode: 7,
    sqliteError: "out of memory",
  });
  assert.doesNotMatch(JSON.stringify(described), /secret PR body/);
  assert.deepEqual(describeQueueReadError("boom"), { errorName: "string" });
});
