// HTTP routes of the service-quiz domain, mounted under `/v1/quizzes` (API,
// loopback + workflow token for writes) and `/api/quizzes` (UI session).

import { QuizRequestError } from "./quiz-service.mjs";

const QUIZ_ID = "([a-z]+-[A-Za-z0-9._-]+)";

/** @implements SPEC-SERVICE-QUIZ-API */
export function isQuizPath(pathname, prefix) {
  return pathname === prefix || pathname.startsWith(`${prefix}/`);
}

function parseLimit(value) {
  if (value === null) return undefined;
  if (!/^\d+$/.test(value)) throw new QuizRequestError(400, "limit must be a positive integer");
  return Number(value);
}

/**
 * Handle one quiz request. Returns false when the path is not a quiz route.
 *
 * @implements SPEC-SERVICE-QUIZ-API
 */
export async function handleQuizRequest({ request, response, url, prefix, quizService, sendJson, readJsonBody }) {
  if (!isQuizPath(url.pathname, prefix)) return false;
  if (!quizService) {
    sendJson(response, 503, { error: "Quiz service is not available." });
    return true;
  }
  const path = url.pathname.slice(prefix.length);
  try {
    if (request.method === "GET" && path === "") {
      const quizzes = quizService.list({
        kind: url.searchParams.get("kind") || null,
        limit: parseLimit(url.searchParams.get("limit")),
      });
      sendJson(response, 200, { quizzes });
      return true;
    }
    if (request.method === "POST" && path === "/daily") {
      const body = await readJsonBody(request, { optional: true }) ?? {};
      const result = await quizService.requestDaily({
        date: typeof body.date === "string" ? body.date : null,
        repository: typeof body.repository === "string" ? body.repository : null,
      });
      sendJson(response, result.created ? 202 : 200, result);
      return true;
    }
    if (request.method === "POST" && path === "/sweep") {
      sendJson(response, 202, await quizService.sweepMerged());
      return true;
    }
    const retry = new RegExp(`^/${QUIZ_ID}/retry$`).exec(path);
    if (request.method === "POST" && retry) {
      sendJson(response, 202, { quiz: quizService.retry(retry[1]) });
      return true;
    }
    const attempts = new RegExp(`^/${QUIZ_ID}/attempts$`).exec(path);
    if (request.method === "POST" && attempts) {
      sendJson(response, 201, { result: quizService.submitAttempt(attempts[1], await readJsonBody(request)) });
      return true;
    }
    const detail = new RegExp(`^/${QUIZ_ID}$`).exec(path);
    if (request.method === "GET" && detail) {
      sendJson(response, 200, { quiz: quizService.get(detail[1]) });
      return true;
    }
    sendJson(response, 404, { error: "Not found." });
  } catch (error) {
    if (error instanceof QuizRequestError) {
      sendJson(response, error.status, { error: error.message });
    } else if (/^Request body /.test(error?.message ?? "")) {
      sendJson(response, 400, { error: error.message });
    } else {
      sendJson(response, 500, { error: "Quiz request failed." });
    }
  }
  return true;
}
