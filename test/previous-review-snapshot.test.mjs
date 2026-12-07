import assert from "node:assert/strict";
import test from "node:test";
import { previousReviewSnapshot } from "../src/previous-review-snapshot.mjs";

test("the previous review snapshot keeps what partial verification reads", () => {
  const pullRequest = {
    id: "pr-1",
    jobId: "job-1",
    headSha: "aaa",
    reviewedHeadSha: "aaa",
    reviewStages: { review: { completed: true, headSha: "aaa", at: null } },
    intentReviewCompleted: true,
    anatomia: { domain: {}, quality: {}, architecture: {} },
    ci: [{ name: "test", status: "passed" }],
    leakage: { totalFindings: 0 },
    security: { status: "passed" },
    reviewer: "codex",
    reviewerOutput: "ok",
    antipatterns: null,
    runtimeVerification: null,
    // 再検証が読まない大きな値。
    reviewReport: { entries: ["x".repeat(10_000)] },
    lifecycleEvents: [{ event: "queued" }],
    body: "PR body",
  };
  const snapshot = previousReviewSnapshot(pullRequest);
  assert.deepEqual(Object.keys(snapshot).sort(), [
    "anatomia", "antipatterns", "ci", "headSha", "id", "intentReviewCompleted", "jobId",
    "leakage", "reviewStages", "reviewedHeadSha", "reviewer", "reviewerOutput",
    "runtimeVerification", "security",
  ]);
  assert.equal(snapshot.anatomia, pullRequest.anatomia);
});

test("a missing pull request has no snapshot", () => {
  assert.equal(previousReviewSnapshot(null), null);
});

test("absent fields stay absent instead of becoming undefined keys", () => {
  assert.deepEqual(previousReviewSnapshot({ id: "pr-1", ci: [] }), { id: "pr-1", ci: [] });
});
