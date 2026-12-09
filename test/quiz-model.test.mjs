import assert from "node:assert/strict";
import test from "node:test";
import { publicQuiz, scoreAttempt, validateAttempt, validateQuestions } from "../src/quiz-model.mjs";
import { readyQuiz, validQuestion, validQuestions } from "./quiz-fixtures.mjs";

test("ten well-formed questions pass and are normalised", () => {
  const raw = validQuestions(["./spec\\architecture.md"]);
  const checked = validateQuestions(raw, { allowedEvidence: ["spec/architecture.md"] });
  assert.equal(checked.ok, true);
  assert.equal(checked.questions.length, 10);
  assert.deepEqual(checked.questions[0].evidence, ["spec/architecture.md"]);
});

test("a quiz that is not exactly ten questions is rejected", () => {
  assert.match(validateQuestions(validQuestions().slice(0, 9)).reason, /expected 10/);
  assert.match(validateQuestions([...validQuestions(), validQuestion(10)]).reason, /expected 10/);
});

test("each question needs four distinct choices and an answer index", () => {
  const three = validQuestions();
  three[2] = { ...three[2], choices: ["あ", "い", "う"] };
  assert.match(validateQuestions(three).reason, /4 choices/);
  const duplicate = validQuestions();
  duplicate[1] = { ...duplicate[1], choices: ["同じ", "同じ", "違う", "別"] };
  assert.match(validateQuestions(duplicate).reason, /duplicate/);
  const badAnswer = validQuestions();
  badAnswer[0] = { ...badAnswer[0], answer: 4 };
  assert.match(validateQuestions(badAnswer).reason, /answer/);
});

test("both categories must appear at least three times", () => {
  const lopsided = validQuestions().map((question, index) => ({
    ...question, category: index < 8 ? "design" : "implementation",
  }));
  assert.match(validateQuestions(lopsided).reason, /at least 3 implementation/);
});

test("evidence outside the material and non-Japanese prompts are rejected", () => {
  assert.match(
    validateQuestions(validQuestions(["src/secret.mjs"]), { allowedEvidence: ["spec/architecture.md"] }).reason,
    /outside the material/,
  );
  const english = validQuestions();
  english[0] = { ...english[0], prompt: "Which module owns state?" };
  assert.match(validateQuestions(english).reason, /not Japanese/);
});

test("the public quiz hides answers, explanations and evidence", () => {
  const view = publicQuiz(readyQuiz());
  assert.equal(view.questions.length, 10);
  for (const question of view.questions) {
    assert.deepEqual(Object.keys(question).sort(), ["category", "choices", "number", "prompt"]);
  }
  assert.equal(publicQuiz(readyQuiz({ status: "generating" })).questions, undefined);
});

test("attempts must answer all ten with indexes and name a respondent", () => {
  assert.equal(validateAttempt({ respondent: "neco", answers: Array(10).fill(0) }).ok, true);
  assert.match(validateAttempt({ respondent: "", answers: Array(10).fill(0) }).reason, /respondent/);
  assert.match(validateAttempt({ respondent: "neco", answers: Array(9).fill(0) }).reason, /10 choices/);
  assert.match(validateAttempt({ respondent: "neco", answers: [...Array(9).fill(0), 7] }).reason, /index/);
});

test("scoring counts correct answers overall and per category", () => {
  const quiz = readyQuiz();
  const perfect = scoreAttempt(quiz, quiz.questions.map((question) => question.answer));
  assert.equal(perfect.correct, 10);
  assert.deepEqual(perfect.byCategory, { design: { correct: 5, total: 5 }, implementation: { correct: 5, total: 5 } });
  const firstWrong = quiz.questions.map((question, index) => index === 0 ? (question.answer + 1) % 4 : question.answer);
  const scored = scoreAttempt(quiz, firstWrong);
  assert.equal(scored.correct, 9);
  assert.equal(scored.results[0].correct, false);
  assert.equal(scored.results[0].explanation, quiz.questions[0].explanation);
});
