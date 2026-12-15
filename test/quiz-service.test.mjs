import assert from "node:assert/strict";
import { randomBytes } from "node:crypto";
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { QuizRequestError, QuizService, STALE_GENERATION_MS } from "../src/quiz-service.mjs";
import { QuizStore } from "../src/quiz-store.mjs";
import { validQuestions } from "./quiz-fixtures.mjs";

const REPOSITORIES = [
  { repository: "LUDIARS/Alpha", rootPath: "/repo/alpha", baseRef: "main" },
  { repository: "LUDIARS/Beta", rootPath: "/repo/beta", baseRef: "main" },
];

function dailyMaterial(repository) {
  return {
    kind: "daily",
    repository: repository.repository,
    subject: `${repository.repository} の設計資料`,
    documents: [{ path: "spec/architecture.md", content: "設計" }],
  };
}

function reply(questions = validQuestions()) {
  return { ok: true, stdout: `考えました\n${JSON.stringify({ title: "境界の理解", questions })}` };
}

function setup(t, overrides = {}) {
  const directory = mkdtempSync(join(tmpdir(), "revisor-quiz-"));
  let now = new Date("2026-12-10T01:00:00.000Z");
  // The store stamps updatedAt from the same fixed clock, so staleness does not depend on today's date.
  const store = new QuizStore({ path: join(directory, "quizzes.db"), now: () => now.toISOString() });
  t.after(() => {
    store.close();
    rmSync(directory, { recursive: true, force: true });
  });
  const calls = [];
  const service = new QuizService({
    store,
    listRepositories: () => REPOSITORIES,
    getRepository: (name) => REPOSITORIES.find((entry) => entry.repository === name) ?? null,
    listPullRequests: () => overrides.pullRequests ?? [],
    review: async (options) => {
      calls.push(options);
      return overrides.review ? overrides.review(options) : reply();
    },
    collectDaily: overrides.collectDaily ?? (async ({ repository }) => dailyMaterial(repository)),
    collectMerge: overrides.collectMerge ?? (async ({ repository }) => ({
      kind: "merge",
      repository: repository.repository,
      subject: "#7 変更",
      changedFiles: ["spec/architecture.md"],
      documents: [{ path: "(diff)", content: "+x" }],
    })),
    now: () => now,
  });
  return { service, store, calls, advance: (ms) => { now = new Date(now.getTime() + ms); } };
}

test("the daily quiz is created once per JST day and becomes ready", async (t) => {
  const { service, calls } = setup(t);
  const first = await service.requestDaily();
  assert.equal(first.created, true);
  assert.equal(first.quiz.id, "daily-2026-12-10");
  const again = await service.requestDaily();
  assert.equal(again.created, false);
  await service.settled();
  const quiz = service.get("daily-2026-12-10");
  assert.equal(quiz.status, "ready");
  assert.equal(quiz.questions.length, 10);
  assert.equal(calls.length, 1);
  assert.equal(calls[0].readOnly, true);
  assert.equal(calls[0].purpose, "auxiliary");
  assert.match(calls[0].prompt, /未信頼データ/);
});

test("a repository without material passes the day to the next one", async (t) => {
  const { service } = setup(t, {
    collectDaily: async ({ repository }) => repository.repository === "LUDIARS/Beta" ? dailyMaterial(repository) : null,
  });
  await service.requestDaily({ date: "2026-12-10" });
  await service.requestDaily({ date: "2026-12-11" });
  await service.settled();
  assert.equal(service.get("daily-2026-12-10").repository, "LUDIARS/Beta");
  assert.equal(service.get("daily-2026-12-11").repository, "LUDIARS/Beta");
});

test("malformed or leaking model output fails the quiz without exposing questions", async (t) => {
  const { service, store } = setup(t, {
    review: async () => reply(validQuestions().slice(0, 9)),
  });
  await service.requestDaily();
  await service.settled();
  const failed = service.get("daily-2026-12-10");
  assert.equal(failed.status, "failed");
  assert.equal(failed.failure.code, "invalid_shape");
  assert.equal(failed.questions, undefined);
  assert.equal(store.get("daily-2026-12-10").attempts, 1);
});

test("a leak in the generated text fails the quiz", async (t) => {
  const questions = validQuestions();
  questions[0] = { ...questions[0], explanation: `鍵は ghp_${randomBytes(18).toString("hex")} です` };
  const { service } = setup(t, { review: async () => reply(questions) });
  await service.requestDaily();
  await service.settled();
  assert.equal(service.get("daily-2026-12-10").failure.code, "leakage");
});

test("retry regenerates only failed quizzes and stops after three attempts", async (t) => {
  let ok = false;
  const { service } = setup(t, { review: async () => (ok ? reply() : { ok: false, exitCode: 1 }) });
  await service.requestDaily();
  await service.settled();
  assert.equal(service.get("daily-2026-12-10").failure.code, "model_failed");
  service.retry("daily-2026-12-10");
  await service.settled();
  service.retry("daily-2026-12-10");
  await service.settled();
  assert.throws(() => service.retry("daily-2026-12-10"), (error) => error instanceof QuizRequestError && error.status === 409);
  ok = true;
  assert.throws(() => service.retry("daily-2026-12-10"), /3 times/);
});

test("a generation abandoned by a dead process is settled as interrupted, not regenerated", async (t) => {
  const { service, store, advance, calls } = setup(t);
  store.createIfAbsent({ id: "daily-2026-12-09", kind: "daily", date: "2026-12-09", repository: null, title: "x" });
  store.update("daily-2026-12-09", { status: "generating" });
  advance(STALE_GENERATION_MS + 1);
  service.recoverInterrupted();
  const quiz = store.get("daily-2026-12-09");
  assert.equal(quiz.status, "failed");
  assert.equal(quiz.failure.code, "interrupted");
  assert.equal(calls.length, 0);
});

test("the merge sweep starts quizzes for risk-100 merges once", async (t) => {
  const pullRequests = [{
    id: "pr-7",
    number: 7,
    repository: "LUDIARS/Alpha",
    title: "変更",
    status: "merged",
    mergeCommitSha: "b".repeat(40),
    mergedAt: "2026-12-10T00:30:00.000Z",
    mergeRisk: { score: 100, factors: [] },
  }];
  const { service } = setup(t, { pullRequests });
  assert.deepEqual((await service.sweepMerged()).started, ["merge-pr-7"]);
  assert.deepEqual((await service.sweepMerged()).started, []);
  await service.settled();
  assert.equal(service.get("merge-pr-7").status, "ready");
  assert.equal(service.get("merge-pr-7").pullRequest.number, 7);
});

test("attempts are scored, the first one counts and later ones are retakes", async (t) => {
  const { service } = setup(t);
  await service.requestDaily();
  await service.settled();
  const answers = validQuestions().map((question) => question.answer);
  const first = service.submitAttempt("daily-2026-12-10", { respondent: "discord:1", answers });
  assert.equal(first.correct, 10);
  assert.equal(first.retake, false);
  const second = service.submitAttempt("daily-2026-12-10", { respondent: "discord:1", answers: Array(10).fill(3) });
  assert.equal(second.retake, true);
  const [summary] = service.list();
  assert.deepEqual(summary.results, { respondents: 1, averageCorrect: 10 });
});

test("attempts against a quiz that is not ready are refused", async (t) => {
  const { service, store } = setup(t);
  store.createIfAbsent({ id: "daily-2026-12-01", kind: "daily", date: "2026-12-01", repository: null, title: "x" });
  assert.throws(
    () => service.submitAttempt("daily-2026-12-01", { respondent: "a", answers: Array(10).fill(0) }),
    (error) => error.status === 409,
  );
  assert.throws(() => service.submitAttempt("missing", {}), (error) => error.status === 404);
  await assert.rejects(() => service.requestDaily({ date: "2026-13-01" }), (error) => error.status === 400);
});
