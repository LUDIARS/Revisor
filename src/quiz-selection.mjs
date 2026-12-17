// Which material a quiz is made from. Deterministic so that the same day and
// the same records always choose the same subject.

import { effectiveMergeRisk } from "./merge-risk.mjs";

export const MERGE_QUIZ_RISK = 100;
export const DEFAULT_QUIZ_SINCE = "2026-12-09T15:00:00.000Z"; // 2026-12-10 00:00 JST
export const MAX_FEATURE_DOCS = 6;
export const MAX_SWEEP_STARTS = 2;

const JST_OFFSET_MS = 9 * 60 * 60 * 1000;
const DAY_MS = 24 * 60 * 60 * 1000;
const DATE_PATTERN = /^\d{4}-\d{2}-\d{2}$/;

/** @implements SPEC-SERVICE-QUIZ-DAILY */
export function jstDate(now = new Date()) {
  return new Date(now.getTime() + JST_OFFSET_MS).toISOString().slice(0, 10);
}

/** @implements SPEC-SERVICE-QUIZ-DAILY */
export function isQuizDate(value) {
  if (typeof value !== "string" || !DATE_PATTERN.test(value)) return false;
  const parsed = new Date(`${value}T00:00:00.000Z`);
  return !Number.isNaN(parsed.getTime()) && parsed.toISOString().slice(0, 10) === value;
}

/** Days since 1970-01-01 for a JST calendar date: the rotation index. */
export function dayNumber(date) {
  if (!isQuizDate(date)) throw new TypeError(`Invalid quiz date '${date}'.`);
  return Math.floor(Date.parse(`${date}T00:00:00.000Z`) / DAY_MS);
}

/**
 * Registered repositories in the order they are tried for a day: the day's
 * repository first, then the rest of the rotation, so an empty repository
 * passes the turn to the next one instead of failing the day.
 *
 * @implements SPEC-SERVICE-QUIZ-DAILY
 */
export function dailyRepositoryOrder(repositories, date) {
  const sorted = [...repositories]
    .filter((entry) => entry && typeof entry.repository === "string")
    .sort((left, right) => left.repository.localeCompare(right.repository));
  if (sorted.length === 0) return [];
  const start = dayNumber(date) % sorted.length;
  return [...sorted.slice(start), ...sorted.slice(0, start)];
}

/** @implements SPEC-SERVICE-QUIZ-DAILY */
export function pickFeatureDocs(paths, date, maximum = MAX_FEATURE_DOCS) {
  const sorted = [...new Set(paths)].sort();
  if (sorted.length <= maximum) return sorted;
  const start = (dayNumber(date) * maximum) % sorted.length;
  const picked = [];
  for (let offset = 0; offset < maximum; offset += 1) {
    picked.push(sorted[(start + offset) % sorted.length]);
  }
  return picked.sort();
}

/** @implements SPEC-SERVICE-QUIZ-MERGE */
export function mergeQuizId(pullRequest) {
  return `merge-${pullRequest.id}`;
}

/** @implements SPEC-SERVICE-QUIZ-DAILY */
export function dailyQuizId(date) {
  return `daily-${date}`;
}

/** @implements SPEC-SERVICE-QUIZ-MERGE */
export function isMergeQuizSubject(pullRequest, { since = DEFAULT_QUIZ_SINCE } = {}) {
  if (!pullRequest || pullRequest.status !== "merged") return false;
  if (typeof pullRequest.mergeCommitSha !== "string" || !pullRequest.mergeCommitSha) return false;
  const mergedAt = Date.parse(pullRequest.mergedAt ?? "");
  if (!Number.isFinite(mergedAt) || mergedAt < Date.parse(since)) return false;
  const score = effectiveMergeRisk(pullRequest)?.score;
  return typeof score === "number" && score >= MERGE_QUIZ_RISK;
}

/**
 * Merged high-risk PRs that do not yet have a quiz, oldest merge first.
 *
 * @implements SPEC-SERVICE-QUIZ-MERGE
 */
export function mergeQuizCandidates(pullRequests, {
  since = DEFAULT_QUIZ_SINCE,
  existingIds = new Set(),
  limit = MAX_SWEEP_STARTS,
} = {}) {
  return pullRequests
    .filter((pullRequest) => isMergeQuizSubject(pullRequest, { since }))
    .filter((pullRequest) => !existingIds.has(mergeQuizId(pullRequest)))
    .sort((left, right) => Date.parse(left.mergedAt) - Date.parse(right.mergedAt))
    .slice(0, limit);
}
