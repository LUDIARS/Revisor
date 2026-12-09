// Use cases of the service-quiz domain: start generation for the day or for a
// high-risk merge, recover interrupted generation, and score attempts.

import { scanTextForLeaks } from "./leakage.mjs";
import {
  collectDailyMaterial as defaultCollectDaily,
  collectMergeMaterial as defaultCollectMerge,
  evidencePaths,
} from "./quiz-material.mjs";
import { publicQuiz, scoreAttempt, validateAttempt, validateQuestions } from "./quiz-model.mjs";
import { parseQuizReply, quizPrompt } from "./quiz-prompt.mjs";
import {
  DEFAULT_QUIZ_SINCE,
  dailyQuizId,
  dailyRepositoryOrder,
  isQuizDate,
  jstDate,
  mergeQuizCandidates,
  mergeQuizId,
} from "./quiz-selection.mjs";
import { runReviewer } from "./reviewer.mjs";

export const QUIZ_TIMEOUT_MS = 6 * 60 * 1000;
export const STALE_GENERATION_MS = 15 * 60 * 1000;
export const MAX_GENERATION_ATTEMPTS = 3;

export class QuizRequestError extends Error {
  constructor(status, message) {
    super(message);
    this.status = status;
  }
}

function quizFailure(code, detail = null) {
  return { code, detail: detail ? String(detail).slice(0, 300) : null };
}

/** @implements SPEC-SERVICE-QUIZ-GENERATION */
export class QuizService {
  #inFlight = new Map();

  constructor({
    store,
    listRepositories,
    getRepository,
    listPullRequests,
    review = runReviewer,
    collectDaily = defaultCollectDaily,
    collectMerge = defaultCollectMerge,
    now = () => new Date(),
    since = DEFAULT_QUIZ_SINCE,
    log = () => {},
  }) {
    if (!store) throw new TypeError("Quiz service requires a quiz store.");
    this.store = store;
    this.listRepositories = listRepositories;
    this.getRepository = getRepository;
    this.listPullRequests = listPullRequests;
    this.review = review;
    this.collectDaily = collectDaily;
    this.collectMerge = collectMerge;
    this.now = now;
    this.since = since;
    this.log = log;
  }

  /** Resolves when every generation started by this process has settled (tests, shutdown). */
  async settled() {
    await Promise.allSettled([...this.#inFlight.values()]);
  }

  list({ kind = null, limit } = {}) {
    if (kind !== null && kind !== "daily" && kind !== "merge") {
      throw new QuizRequestError(400, "kind must be daily or merge");
    }
    return this.store.list({ kind, limit }).map((quiz) => ({
      ...publicQuiz(quiz),
      questions: undefined,
      results: this.#summary(quiz.id),
    }));
  }

  get(id) {
    const quiz = this.store.get(id);
    if (!quiz) throw new QuizRequestError(404, "quiz not found");
    return publicQuiz(quiz);
  }

  #summary(quizId) {
    const firsts = this.store.listAttempts(quizId).filter((attempt) => !attempt.retake);
    if (firsts.length === 0) return { respondents: 0, averageCorrect: null };
    const total = firsts.reduce((sum, attempt) => sum + attempt.correct, 0);
    return { respondents: firsts.length, averageCorrect: Math.round((total / firsts.length) * 10) / 10 };
  }

  /** @implements SPEC-SERVICE-QUIZ-DAILY */
  async requestDaily({ date = null, repository = null } = {}) {
    this.recoverInterrupted();
    const day = date ?? jstDate(this.now());
    if (!isQuizDate(day)) throw new QuizRequestError(400, "date must be YYYY-MM-DD");
    if (repository !== null && !await this.getRepository(repository)) {
      throw new QuizRequestError(404, "repository is not registered");
    }
    const { created, quiz } = this.store.createIfAbsent({
      id: dailyQuizId(day),
      kind: "daily",
      date: day,
      repository,
      title: `デイリークイズ ${day}`,
    });
    if (created) this.#start(quiz.id, () => this.#dailyMaterial(day, repository));
    return { created, quiz: publicQuiz(this.store.get(quiz.id)) };
  }

  async #dailyMaterial(date, requested) {
    const order = requested
      ? [await this.getRepository(requested)].filter(Boolean)
      : dailyRepositoryOrder(await this.listRepositories(), date);
    for (const repository of order) {
      try {
        const material = await this.collectDaily({ repository, date });
        if (material) return { material, repository };
      } catch (error) {
        this.log("quiz_material_unreadable", {
          repository: repository.repository,
          error: error instanceof Error ? error.message : String(error),
        });
      }
    }
    return null;
  }

  /** @implements SPEC-SERVICE-QUIZ-MERGE */
  async sweepMerged() {
    this.recoverInterrupted();
    const candidates = mergeQuizCandidates(await this.listPullRequests(), {
      since: this.since,
      existingIds: this.store.listIds(),
    });
    const started = [];
    for (const pullRequest of candidates) {
      const { created, quiz } = this.store.createIfAbsent({
        id: mergeQuizId(pullRequest),
        kind: "merge",
        repository: pullRequest.repository,
        pullRequest: { id: pullRequest.id, number: pullRequest.number ?? null, title: pullRequest.title ?? "" },
        title: `マージ差分クイズ #${pullRequest.number ?? pullRequest.id} ${pullRequest.title ?? ""}`.trim().slice(0, 120),
      });
      if (!created) continue;
      this.#start(quiz.id, () => this.#mergeMaterial(pullRequest));
      started.push(quiz.id);
    }
    return { started };
  }

  async #mergeMaterial(pullRequest) {
    const repository = await this.getRepository(pullRequest.repository);
    if (!repository) return null;
    const material = await this.collectMerge({ repository, pullRequest });
    return material ? { material, repository } : null;
  }

  /** @implements SPEC-SERVICE-QUIZ-GENERATION */
  retry(id) {
    this.recoverInterrupted();
    const quiz = this.store.get(id);
    if (!quiz) throw new QuizRequestError(404, "quiz not found");
    if (quiz.status !== "failed") throw new QuizRequestError(409, "only a failed quiz can be retried");
    if (quiz.attempts >= MAX_GENERATION_ATTEMPTS) {
      throw new QuizRequestError(409, `generation already tried ${quiz.attempts} times`);
    }
    const loader = quiz.kind === "daily"
      ? () => this.#dailyMaterial(quiz.date, quiz.repository ?? null)
      : async () => {
        const pullRequest = (await this.listPullRequests()).find((entry) => entry.id === quiz.pullRequest?.id);
        return pullRequest ? this.#mergeMaterial(pullRequest) : null;
      };
    this.#start(id, loader);
    return publicQuiz(this.store.get(id));
  }

  /**
   * A generation that was running when the process died stays `generating`.
   * Settle it as failed instead of regenerating an unknown outcome.
   */
  recoverInterrupted() {
    const cutoff = this.now().getTime() - STALE_GENERATION_MS;
    for (const quiz of this.store.list({ limit: 200 })) {
      if (quiz.status !== "generating" || this.#inFlight.has(quiz.id)) continue;
      if (Date.parse(quiz.updatedAt) > cutoff) continue;
      this.store.update(quiz.id, (current) => current.status === "generating"
        ? { status: "failed", failure: quizFailure("interrupted") }
        : null);
    }
  }

  #start(id, loadMaterial) {
    if (this.#inFlight.has(id)) return;
    this.store.update(id, (current) => ({
      status: "generating",
      failure: null,
      attempts: (current.attempts ?? 0) + 1,
    }));
    const run = this.#generate(id, loadMaterial)
      .catch((error) => {
        this.store.update(id, { status: "failed", failure: quizFailure("internal_error", error?.message) });
      })
      .finally(() => this.#inFlight.delete(id));
    this.#inFlight.set(id, run);
  }

  async #generate(id, loadMaterial) {
    const fail = (code, detail) => this.store.update(id, { status: "failed", failure: quizFailure(code, detail) });
    const loaded = await loadMaterial();
    if (!loaded) return fail("no_material");
    const { material, repository } = loaded;
    const result = await this.review({
      cwd: repository.rootPath,
      prompt: quizPrompt(material),
      readOnly: true,
      purpose: "auxiliary",
      effort: "medium",
      timeoutMs: QUIZ_TIMEOUT_MS,
    });
    if (!result?.ok) return fail("model_failed", `exit ${result?.exitCode ?? "unknown"}`);
    const reply = parseQuizReply(result.stdout);
    if (!reply) return fail("unparseable_reply");
    const checked = validateQuestions(reply.questions, { allowedEvidence: evidencePaths(material) });
    if (!checked.ok) return fail("invalid_shape", checked.reason);
    const leakage = scanTextForLeaks(JSON.stringify({ title: reply.title, questions: checked.questions }, null, 1), "quiz");
    if (leakage.totalFindings > 0) return fail("leakage", leakage.findings.map((finding) => finding.rule).join(","));
    const subject = reply.title || material.subject;
    return this.store.update(id, (current) => ({
      status: "ready",
      repository: material.repository,
      title: current.kind === "daily" ? `デイリークイズ ${current.date} — ${subject}` : current.title,
      subject: material.subject,
      questions: checked.questions,
      readyAt: this.now().toISOString(),
      failure: null,
    }));
  }

  /** @implements SPEC-SERVICE-QUIZ-ATTEMPT */
  submitAttempt(id, body) {
    const quiz = this.store.get(id);
    if (!quiz) throw new QuizRequestError(404, "quiz not found");
    if (quiz.status !== "ready") throw new QuizRequestError(409, "quiz is not ready");
    const attempt = validateAttempt(body);
    if (!attempt.ok) throw new QuizRequestError(400, attempt.reason);
    const score = scoreAttempt(quiz, attempt.answers);
    const stored = this.store.addAttempt({
      quizId: id,
      respondent: attempt.respondent,
      answers: attempt.answers,
      score,
    });
    return { attemptId: stored.id, retake: stored.retake, quizId: id, title: quiz.title, ...score };
  }
}
