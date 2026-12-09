import assert from "node:assert/strict";
import test from "node:test";
import {
  dailyRepositoryOrder,
  isMergeQuizSubject,
  isQuizDate,
  jstDate,
  mergeQuizCandidates,
  pickFeatureDocs,
} from "../src/quiz-selection.mjs";

const SINCE = "2026-12-09T15:00:00.000Z";

function mergedPr(overrides = {}) {
  return {
    id: "pr-1",
    number: 1,
    status: "merged",
    mergeCommitSha: "a".repeat(40),
    mergedAt: "2026-12-10T01:00:00.000Z",
    mergeRisk: { score: 100, factors: [{ code: "blocked", points: 100 }] },
    ...overrides,
  };
}

test("the JST date rolls over at 15:00 UTC", () => {
  assert.equal(jstDate(new Date("2026-12-09T14:59:59.000Z")), "2026-12-09");
  assert.equal(jstDate(new Date("2026-12-09T15:00:00.000Z")), "2026-12-10");
  assert.equal(isQuizDate("2026-02-30"), false);
  assert.equal(isQuizDate("2026-12-10"), true);
});

test("the daily rotation is deterministic and keeps every repository as a fallback", () => {
  const repositories = [{ repository: "c" }, { repository: "a" }, { repository: "b" }];
  const day = dailyRepositoryOrder(repositories, "2026-12-10").map((entry) => entry.repository);
  const next = dailyRepositoryOrder(repositories, "2026-12-11").map((entry) => entry.repository);
  assert.deepEqual([...day].sort(), ["a", "b", "c"]);
  assert.notEqual(day[0], next[0]);
  assert.deepEqual(dailyRepositoryOrder(repositories, "2026-12-10"), dailyRepositoryOrder(repositories, "2026-12-10"));
});

test("feature documents rotate within the cap", () => {
  const paths = Array.from({ length: 20 }, (_, index) => `spec/feature/f${String(index).padStart(2, "0")}.md`);
  const today = pickFeatureDocs(paths, "2026-12-10");
  assert.equal(today.length, 6);
  assert.notDeepEqual(today, pickFeatureDocs(paths, "2026-12-11"));
  assert.deepEqual(pickFeatureDocs(paths.slice(0, 3), "2026-12-10"), paths.slice(0, 3));
});

test("only merged PRs at effective risk 100 after the start date are subjects", () => {
  assert.equal(isMergeQuizSubject(mergedPr(), { since: SINCE }), true);
  assert.equal(isMergeQuizSubject(mergedPr({ mergeRisk: { score: 99, factors: [] } }), { since: SINCE }), false);
  assert.equal(isMergeQuizSubject(mergedPr({ status: "open" }), { since: SINCE }), false);
  assert.equal(isMergeQuizSubject(mergedPr({ mergedAt: "2026-12-01T00:00:00.000Z" }), { since: SINCE }), false);
  assert.equal(isMergeQuizSubject(mergedPr({ mergeCommitSha: null }), { since: SINCE }), false);
});

test("candidates skip existing quizzes, oldest first, capped", () => {
  const prs = [
    mergedPr({ id: "late", mergedAt: "2026-12-10T05:00:00.000Z" }),
    mergedPr({ id: "early", mergedAt: "2026-12-10T02:00:00.000Z" }),
    mergedPr({ id: "done", mergedAt: "2026-12-10T01:00:00.000Z" }),
    mergedPr({ id: "third", mergedAt: "2026-12-10T06:00:00.000Z" }),
  ];
  const picked = mergeQuizCandidates(prs, { since: SINCE, existingIds: new Set(["merge-done"]) });
  assert.deepEqual(picked.map((entry) => entry.id), ["early", "late"]);
});
