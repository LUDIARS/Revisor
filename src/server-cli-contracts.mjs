import { assertRepositoryWorkflow } from "./repository-workflow.mjs";

// CLI・hook がサーバの API へ送る本文の検証 (spec/feature/db-access-boundary.md)。
// これらは以前 CLI・hook のプロセスの中で DB へ直接書いていた値で、API になったので
// サーバの入口で形を確かめる。

const PUSH_GUARD_STATUSES = new Set([
  "safe",
  "amend_required",
  "branch_push_blocked",
  "revisor_publication_required",
]);
const HANDOFF_STATUSES = new Set([
  "awaiting_approval",
  "approved",
  "attempting",
  "published",
  "unknown",
  "rejected",
]);
const MAX_TEXT = 4096;

function object(value, label) {
  if (!value || typeof value !== "object" || Array.isArray(value)) {
    throw new Error(`${label} must be an object.`);
  }
  return value;
}

function text(value, label, { max = MAX_TEXT } = {}) {
  if (typeof value !== "string" || !value.trim() || value.length > max) {
    throw new Error(`${label} must be a non-empty string of at most ${max} characters.`);
  }
  return value;
}

function optionalText(value, label) {
  if (value === undefined || value === null) return null;
  return text(value, label);
}

function timestamp(value, label) {
  text(value, label, { max: 64 });
  if (!/^\d{4}-\d{2}-\d{2}T/.test(value) || Number.isNaN(Date.parse(value))) {
    throw new Error(`${label} must be an ISO timestamp.`);
  }
  return value;
}

function optionalFlag(value, label) {
  if (value === undefined || value === null) return false;
  if (typeof value !== "boolean") throw new Error(`${label} must be a boolean.`);
  return value;
}

/** `POST /v1/local-prs/:id/merge` の任意の本文。 */
export function validateMergeOptions(body) {
  if (body === null || body === undefined) return { deferPush: false };
  object(body, "Request body");
  return { deferPush: optionalFlag(body.defer_push, "defer_push") };
}

/** `POST /v1/local-prs/:id/bypass-merge`。 理由が後追いレビューの手掛かりなので必須。 */
export function validateBypassMerge(body) {
  object(body, "Request body");
  return {
    reason: text(body.reason, "reason"),
    deferPush: optionalFlag(body.defer_push, "defer_push"),
  };
}

/** `POST /v1/local-prs/:id/force-retry`。 */
export function validateForceRetry(body) {
  if (body === null || body === undefined) return { fastLane: false };
  object(body, "Request body");
  return { fastLane: optionalFlag(body.fast_lane, "fast_lane") };
}

/** `POST /v1/local-prs/:id/bypass-reviewed`。 */
export function validateBypassReviewed(body) {
  if (body === null || body === undefined) return { note: null };
  object(body, "Request body");
  return { note: optionalText(body.note, "note") };
}

/** `PATCH /v1/repositories/:id/workflow`。 */
export function validateWorkflowChange(body) {
  object(body, "Request body");
  return { workflow: assertRepositoryWorkflow(body.workflow, "workflow") };
}

/** `POST /v1/publish-pending`。 */
export function validatePublishPending(body) {
  if (body === null || body === undefined) return { repository: null };
  object(body, "Request body");
  return { repository: optionalText(body.repository, "repository") };
}

function stringList(value, label) {
  if (!Array.isArray(value) || value.some((item) => typeof item !== "string" || item.length > MAX_TEXT)) {
    throw new Error(`${label} must be an array of strings.`);
  }
  return value;
}

/** `POST /v1/repositories/:id/push-guard`。 hook の判定結果の記録。 */
export function validatePushGuardRecord(body) {
  object(body, "Request body");
  const pushGuard = object(body.pushGuard, "pushGuard");
  if (!PUSH_GUARD_STATUSES.has(pushGuard.status)) throw new Error("pushGuard.status is unsupported.");
  if (!Number.isInteger(pushGuard.scannedAddedLines) || pushGuard.scannedAddedLines < 0) {
    throw new Error("pushGuard.scannedAddedLines must be a non-negative integer.");
  }
  if (!Array.isArray(pushGuard.findings) || pushGuard.findings.some((finding) =>
    !finding || typeof finding !== "object" || Array.isArray(finding))) {
    throw new Error("pushGuard.findings must be an array of objects.");
  }
  return {
    status: pushGuard.status,
    checkedAt: timestamp(pushGuard.checkedAt, "pushGuard.checkedAt"),
    scannedAddedLines: pushGuard.scannedAddedLines,
    findings: pushGuard.findings,
    ...(pushGuard.blockedRefs === undefined
      ? {}
      : { blockedRefs: stringList(pushGuard.blockedRefs, "pushGuard.blockedRefs") }),
  };
}

/** `POST /v1/push-handoffs`。 台帳に awaiting_approval の行を作る。 */
export function validateHandoffCreation(body) {
  object(body, "Request body");
  const handoff = object(body.handoff, "handoff");
  text(handoff.id, "handoff.id", { max: 200 });
  return {
    handoff,
    sessionId: text(body.sessionId, "sessionId", { max: 200 }),
    digest: text(body.digest, "digest", { max: 200 }),
    now: timestamp(body.now, "now"),
  };
}

/** `POST /v1/push-handoffs/:id/transition`。 */
export function validateHandoffTransition(body) {
  object(body, "Request body");
  if (!HANDOFF_STATUSES.has(body.from) || !HANDOFF_STATUSES.has(body.to)) {
    throw new Error("from and to must be push handoff statuses.");
  }
  return {
    from: body.from,
    to: body.to,
    detail: object(body.detail, "detail"),
    now: timestamp(body.now, "now"),
  };
}
