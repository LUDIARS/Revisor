// Quiz and attempt records. Kept in their own SQLite file next to the PR state
// so that a broken quiz store never reaches review or merge.

import { randomUUID } from "node:crypto";
import { mkdirSync } from "node:fs";
import { dirname, join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import { resolveStateAnchorPath } from "./revisor-db.mjs";

// quizzes.db は審査の状態 DB (SQLite / Postgres の port) と別の SQLite ファイルなので、
// 書き込みの直列化はここで BEGIN IMMEDIATE を直接取る。
function withImmediateTransaction(database, work) {
  database.exec("BEGIN IMMEDIATE");
  try {
    const result = work();
    database.exec("COMMIT");
    return result;
  } catch (error) {
    try { database.exec("ROLLBACK"); } catch { /* the original error matters */ }
    throw error;
  }
}

export const QUIZ_DB_FILE = "quizzes.db";
const DEFAULT_LIST_LIMIT = 30;
const MAX_LIST_LIMIT = 200;

/** @implements SPEC-SERVICE-QUIZ-STORE */
export function resolveQuizDbPath(env = process.env) {
  return join(dirname(resolveStateAnchorPath(env)), QUIZ_DB_FILE);
}

function openQuizDatabase(path) {
  mkdirSync(dirname(path), { recursive: true });
  const database = new DatabaseSync(path);
  database.exec("PRAGMA busy_timeout = 60000");
  database.exec("PRAGMA journal_mode = WAL");
  database.exec(`
    CREATE TABLE IF NOT EXISTS quizzes (
      id TEXT PRIMARY KEY,
      kind TEXT NOT NULL,
      created_at TEXT NOT NULL,
      record TEXT NOT NULL
    );
    CREATE INDEX IF NOT EXISTS quizzes_created ON quizzes (created_at);
    CREATE TABLE IF NOT EXISTS quiz_attempts (
      id TEXT PRIMARY KEY,
      quiz_id TEXT NOT NULL,
      respondent TEXT NOT NULL,
      created_at TEXT NOT NULL,
      record TEXT NOT NULL
    );
    CREATE INDEX IF NOT EXISTS quiz_attempts_quiz ON quiz_attempts (quiz_id, created_at);
  `);
  return database;
}

/** @implements SPEC-SERVICE-QUIZ-STORE */
export class QuizStore {
  #database = null;

  constructor({ path = resolveQuizDbPath(), now = () => new Date().toISOString(), createId = randomUUID } = {}) {
    this.path = path;
    this.now = now;
    this.createId = createId;
  }

  #db() {
    this.#database ??= openQuizDatabase(this.path);
    return this.#database;
  }

  close() {
    this.#database?.close();
    this.#database = null;
  }

  get(id) {
    const row = this.#db().prepare("SELECT record FROM quizzes WHERE id = ?").get(id);
    return row ? JSON.parse(row.record) : null;
  }

  listIds() {
    return new Set(this.#db().prepare("SELECT id FROM quizzes").all().map((row) => row.id));
  }

  list({ kind = null, limit = DEFAULT_LIST_LIMIT } = {}) {
    const bounded = Math.max(1, Math.min(MAX_LIST_LIMIT, Number.isInteger(limit) ? limit : DEFAULT_LIST_LIMIT));
    const rows = kind
      ? this.#db().prepare("SELECT record FROM quizzes WHERE kind = ? ORDER BY created_at DESC LIMIT ?").all(kind, bounded)
      : this.#db().prepare("SELECT record FROM quizzes ORDER BY created_at DESC LIMIT ?").all(bounded);
    return rows.map((row) => JSON.parse(row.record));
  }

  /** Insert unless the id exists; the same day or PR never makes two quizzes. */
  createIfAbsent(fields) {
    const database = this.#db();
    return withImmediateTransaction(database, () => {
      const existing = this.get(fields.id);
      if (existing) return { created: false, quiz: existing };
      const quiz = {
        status: "pending",
        attempts: 0,
        failure: null,
        questions: [],
        ...fields,
        createdAt: this.now(),
        updatedAt: this.now(),
      };
      database.prepare("INSERT INTO quizzes (id, kind, created_at, record) VALUES (?, ?, ?, ?)")
        .run(quiz.id, quiz.kind, quiz.createdAt, JSON.stringify(quiz));
      return { created: true, quiz };
    });
  }

  /** Apply `patchOf(current)` atomically; `null` from patchOf leaves the record unchanged. */
  update(id, patchOf) {
    const database = this.#db();
    return withImmediateTransaction(database, () => {
      const current = this.get(id);
      if (!current) return null;
      const patch = typeof patchOf === "function" ? patchOf(current) : patchOf;
      if (!patch) return current;
      const next = { ...current, ...patch, updatedAt: this.now() };
      database.prepare("UPDATE quizzes SET record = ? WHERE id = ?").run(JSON.stringify(next), id);
      return next;
    });
  }

  /** @implements SPEC-SERVICE-QUIZ-ATTEMPT */
  addAttempt({ quizId, respondent, answers, score }) {
    const database = this.#db();
    return withImmediateTransaction(database, () => {
      const previous = database.prepare(
        "SELECT COUNT(*) AS count FROM quiz_attempts WHERE quiz_id = ? AND respondent = ?",
      ).get(quizId, respondent).count;
      const attempt = {
        id: this.createId(),
        quizId,
        respondent,
        answers,
        correct: score.correct,
        total: score.total,
        byCategory: score.byCategory,
        retake: previous > 0,
        createdAt: this.now(),
      };
      database.prepare(
        "INSERT INTO quiz_attempts (id, quiz_id, respondent, created_at, record) VALUES (?, ?, ?, ?, ?)",
      ).run(attempt.id, quizId, respondent, attempt.createdAt, JSON.stringify(attempt));
      return attempt;
    });
  }

  listAttempts(quizId) {
    return this.#db()
      .prepare("SELECT record FROM quiz_attempts WHERE quiz_id = ? ORDER BY created_at ASC")
      .all(quizId)
      .map((row) => JSON.parse(row.record));
  }
}
