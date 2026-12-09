import assert from "node:assert/strict";
import test from "node:test";
import { handleQuizRequest, isQuizPath } from "../src/quiz-http.mjs";
import { QuizRequestError } from "../src/quiz-service.mjs";

function call({ method = "GET", path, body = null, quizService }) {
  const sent = {};
  const response = {};
  const sendJson = (_response, status, payload) => {
    sent.status = status;
    sent.body = payload;
  };
  const readJsonBody = async (_request, { optional = false } = {}) => {
    if (body === null && optional) return null;
    if (body === "invalid") throw new Error("Request body must be valid JSON.");
    return body;
  };
  const url = new URL(`http://127.0.0.1${path}`);
  return handleQuizRequest({
    request: { method }, response, url, prefix: "/v1/quizzes", quizService, sendJson, readJsonBody,
  }).then((handled) => ({ handled, ...sent }));
}

const service = {
  list: ({ kind, limit }) => [{ id: "daily-2026-12-10", kind, limit }],
  get: (id) => {
    if (id !== "daily-2026-12-10") throw new QuizRequestError(404, "quiz not found");
    return { id };
  },
  requestDaily: ({ date }) => ({ created: date === null, quiz: { id: "daily-x" } }),
  sweepMerged: () => ({ started: ["merge-pr-1"] }),
  retry: (id) => ({ id }),
  submitAttempt: (id, body) => ({ quizId: id, respondent: body.respondent }),
};

test("only quiz paths are claimed", async () => {
  assert.equal(isQuizPath("/v1/quizzes", "/v1/quizzes"), true);
  assert.equal(isQuizPath("/v1/quizzesx", "/v1/quizzes"), false);
  assert.equal((await call({ path: "/v1/local-prs", quizService: service })).handled, false);
});

test("routes map to the service and its status codes", async () => {
  assert.deepEqual((await call({ path: "/v1/quizzes?kind=daily&limit=5", quizService: service })).body,
    { quizzes: [{ id: "daily-2026-12-10", kind: "daily", limit: 5 }] });
  assert.equal((await call({ method: "POST", path: "/v1/quizzes/daily", quizService: service })).status, 202);
  assert.equal((await call({ method: "POST", path: "/v1/quizzes/daily", body: { date: "2026-12-01" }, quizService: service })).status, 200);
  assert.deepEqual((await call({ method: "POST", path: "/v1/quizzes/sweep", quizService: service })).body, { started: ["merge-pr-1"] });
  const attempt = await call({
    method: "POST", path: "/v1/quizzes/daily-2026-12-10/attempts", body: { respondent: "a" }, quizService: service,
  });
  assert.equal(attempt.status, 201);
  assert.equal(attempt.body.result.quizId, "daily-2026-12-10");
  assert.equal((await call({ path: "/v1/quizzes/daily-2026-12-10", quizService: service })).status, 200);
});

test("domain errors keep their status and bad input is a 400", async () => {
  assert.equal((await call({ path: "/v1/quizzes/merge-none", quizService: service })).status, 404);
  assert.equal((await call({ path: "/v1/quizzes?limit=x", quizService: service })).status, 400);
  assert.equal((await call({
    method: "POST", path: "/v1/quizzes/daily-2026-12-10/attempts", body: "invalid", quizService: service,
  })).status, 400);
  assert.equal((await call({ path: "/v1/quizzes/unknown/thing", quizService: service })).status, 404);
  assert.equal((await call({ path: "/v1/quizzes", quizService: null })).status, 503);
});
