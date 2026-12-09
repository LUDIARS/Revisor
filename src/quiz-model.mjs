// The shape of one service-understanding quiz and its deterministic scoring.
// Pure functions only: generation, storage and transport live elsewhere.

export const QUIZ_SIZE = 10;
export const CHOICE_COUNT = 4;
export const QUIZ_CATEGORIES = Object.freeze(["design", "implementation"]);
export const MIN_PER_CATEGORY = 3;

const MAX_PROMPT_CHARS = 400;
const MAX_CHOICE_CHARS = 200;
const MAX_EXPLANATION_CHARS = 400;
const MAX_EVIDENCE = 3;
const MAX_RESPONDENT_CHARS = 80;
const JAPANESE_CHARACTER = /[぀-ヿ㐀-鿿豈-﫿]/;
const CONTROL_CHARACTERS = /[\u0000-\u0008\u000b\u000c\u000e-\u001f\u007f]/g;

function cleanText(value, maximum) {
  if (typeof value !== "string") return null;
  const text = value.replace(CONTROL_CHARACTERS, " ").trim();
  if (!text || text.length > maximum) return null;
  return text;
}

function normalizePath(value) {
  return typeof value === "string" ? value.trim().replace(/\\/g, "/").replace(/^\.\//, "") : "";
}

/**
 * Validate a generated quiz against SPEC-SERVICE-QUIZ-SHAPE.
 * `allowedEvidence` is the set of paths the material contained; evidence
 * outside it means the model cited something it was not shown.
 *
 * @implements SPEC-SERVICE-QUIZ-SHAPE
 */
export function validateQuestions(raw, { allowedEvidence = null } = {}) {
  if (!Array.isArray(raw)) return { ok: false, reason: "questions must be an array" };
  if (raw.length !== QUIZ_SIZE) {
    return { ok: false, reason: `expected ${QUIZ_SIZE} questions, got ${raw.length}` };
  }
  const allowed = allowedEvidence ? new Set([...allowedEvidence].map(normalizePath)) : null;
  const questions = [];
  for (const [index, entry] of raw.entries()) {
    const label = `question ${index + 1}`;
    if (!entry || typeof entry !== "object") return { ok: false, reason: `${label} is not an object` };
    const category = entry.category;
    if (!QUIZ_CATEGORIES.includes(category)) {
      return { ok: false, reason: `${label} has an unknown category` };
    }
    const prompt = cleanText(entry.prompt, MAX_PROMPT_CHARS);
    if (!prompt || !JAPANESE_CHARACTER.test(prompt)) {
      return { ok: false, reason: `${label} prompt is missing, too long or not Japanese` };
    }
    if (!Array.isArray(entry.choices) || entry.choices.length !== CHOICE_COUNT) {
      return { ok: false, reason: `${label} must have ${CHOICE_COUNT} choices` };
    }
    const choices = entry.choices.map((choice) => cleanText(choice, MAX_CHOICE_CHARS));
    if (choices.some((choice) => choice === null)) {
      return { ok: false, reason: `${label} has an empty or too long choice` };
    }
    if (new Set(choices).size !== CHOICE_COUNT) {
      return { ok: false, reason: `${label} has duplicate choices` };
    }
    const answer = entry.answer;
    if (!Number.isInteger(answer) || answer < 0 || answer >= CHOICE_COUNT) {
      return { ok: false, reason: `${label} answer must be an index 0-${CHOICE_COUNT - 1}` };
    }
    const explanation = cleanText(entry.explanation, MAX_EXPLANATION_CHARS);
    if (!explanation) return { ok: false, reason: `${label} explanation is missing or too long` };
    if (!Array.isArray(entry.evidence) || entry.evidence.length < 1 || entry.evidence.length > MAX_EVIDENCE) {
      return { ok: false, reason: `${label} must cite 1-${MAX_EVIDENCE} evidence paths` };
    }
    const evidence = entry.evidence.map(normalizePath);
    if (evidence.some((path) => !path)) return { ok: false, reason: `${label} has an empty evidence path` };
    if (allowed && evidence.some((path) => !allowed.has(path))) {
      return { ok: false, reason: `${label} cites a path outside the material` };
    }
    questions.push({ category, prompt, choices, answer, explanation, evidence });
  }
  for (const category of QUIZ_CATEGORIES) {
    const count = questions.filter((question) => question.category === category).length;
    if (count < MIN_PER_CATEGORY) {
      return { ok: false, reason: `needs at least ${MIN_PER_CATEGORY} ${category} questions, got ${count}` };
    }
  }
  return { ok: true, questions };
}

/**
 * What a respondent sees before answering: no answers, explanations or evidence.
 *
 * @implements SPEC-SERVICE-QUIZ-ATTEMPT
 */
export function publicQuiz(quiz) {
  const base = {
    id: quiz.id,
    kind: quiz.kind,
    status: quiz.status,
    title: quiz.title,
    repository: quiz.repository,
    date: quiz.date ?? null,
    pullRequest: quiz.pullRequest ?? null,
    createdAt: quiz.createdAt,
    readyAt: quiz.readyAt ?? null,
    failure: quiz.status === "failed" ? quiz.failure ?? null : null,
  };
  if (quiz.status !== "ready") return base;
  return {
    ...base,
    questions: quiz.questions.map((question, index) => ({
      number: index + 1,
      category: question.category,
      prompt: question.prompt,
      choices: [...question.choices],
    })),
  };
}

/** @implements SPEC-SERVICE-QUIZ-ATTEMPT */
export function validateAttempt(body) {
  if (!body || typeof body !== "object") return { ok: false, reason: "body must be an object" };
  const respondent = cleanText(body.respondent, MAX_RESPONDENT_CHARS);
  if (!respondent) return { ok: false, reason: `respondent must be 1-${MAX_RESPONDENT_CHARS} characters` };
  const { answers } = body;
  if (!Array.isArray(answers) || answers.length !== QUIZ_SIZE) {
    return { ok: false, reason: `answers must list ${QUIZ_SIZE} choices` };
  }
  if (answers.some((answer) => !Number.isInteger(answer) || answer < 0 || answer >= CHOICE_COUNT)) {
    return { ok: false, reason: `each answer must be an index 0-${CHOICE_COUNT - 1}` };
  }
  return { ok: true, respondent, answers: [...answers] };
}

/**
 * Deterministic scoring of one complete attempt.
 *
 * @implements SPEC-SERVICE-QUIZ-ATTEMPT
 */
export function scoreAttempt(quiz, answers) {
  const results = quiz.questions.map((question, index) => ({
    number: index + 1,
    category: question.category,
    chosen: answers[index],
    answer: question.answer,
    correct: answers[index] === question.answer,
    explanation: question.explanation,
    evidence: [...question.evidence],
  }));
  const byCategory = Object.fromEntries(QUIZ_CATEGORIES.map((category) => {
    const scoped = results.filter((result) => result.category === category);
    return [category, { correct: scoped.filter((result) => result.correct).length, total: scoped.length }];
  }));
  return {
    correct: results.filter((result) => result.correct).length,
    total: results.length,
    byCategory,
    results,
  };
}
