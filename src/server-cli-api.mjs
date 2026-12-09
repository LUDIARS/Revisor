import { HandoffTransitionConflictError } from "./push-handoff-store.mjs";
import {
  validateBypassMerge,
  validateBypassReviewed,
  validateForceRetry,
  validateHandoffCreation,
  validateHandoffTransition,
  validatePublishPending,
  validatePushGuardRecord,
  validateWorkflowChange,
} from "./server-cli-contracts.mjs";
import { readJsonBody, sendJson } from "./ui-server.mjs";

// CLI・hook のための API (spec/feature/db-access-boundary.md)。
//
// これらの操作は以前、CLI と hook のプロセスが状態 DB を直接開いて行っていた。 DB に
// 触るのをサーバだけにしたので、同じ操作をサーバの loopback API として出す。 UI と
// Concordia は使わない。 呼ぶ側は loopback から、 workflow token を付けて呼ぶ
// (server.mjs の認可を通ったあとでここへ来る)。

/** push guard の結果は検出の一覧を含むので、通常の本文の上限より大きく取る。 */
const PUSH_GUARD_BODY_BYTES = 1024 * 1024;
/** push handoff の文書は 64 KiB まで。 包みの分の余裕を見る。 */
const HANDOFF_BODY_BYTES = 256 * 1024;

const ROUTES = [
  ["GET", /^\/v1\/local-prs\/number\/([^/]+)$/, "pullRequestByNumber"],
  ["POST", /^\/v1\/local-prs\/([^/]+)\/bypass-merge$/, "bypassMerge"],
  ["POST", /^\/v1\/local-prs\/([^/]+)\/force-retry$/, "forceRetry"],
  ["POST", /^\/v1\/local-prs\/([^/]+)\/bypass-reviewed$/, "bypassReviewed"],
  ["PATCH", /^\/v1\/repositories\/([^/]+)\/workflow$/, "repositoryWorkflow"],
  ["POST", /^\/v1\/repositories\/([^/]+)\/push-guard$/, "pushGuard"],
  ["POST", /^\/v1\/publish-pending$/, "publishPending"],
  ["POST", /^\/v1\/sweep$/, "sweep"],
  ["POST", /^\/v1\/push-handoffs$/, "createHandoff"],
  ["GET", /^\/v1\/push-handoffs\/([^/]+)$/, "findHandoff"],
  ["POST", /^\/v1\/push-handoffs\/([^/]+)\/transition$/, "transitionHandoff"],
];

/** server.mjs の「loopback 限定の API」の判定に足す。 */
export function isCliApi(pathname) {
  return ROUTES.some(([, pattern]) => pattern.test(pathname));
}

/**
 * GET でも token を要るもの。 push handoff の台帳は承認の記録 (セッションの id と
 * 承認の理由) を持つので、読み取りも変更と同じ扱いにする。
 */
export function cliApiRequiresTokenForRead(pathname) {
  return pathname.startsWith("/v1/push-handoffs");
}

function notFound(response, what) {
  sendJson(response, 404, { error: `${what} not found.` });
}

async function registeredRepository(localPrService, identifier) {
  const repositories = await localPrService.store?.listRepositories?.() ?? [];
  const wanted = identifier.toLowerCase();
  return repositories.find((entry) =>
    entry.id === identifier || String(entry.repository).toLowerCase() === wanted) ?? null;
}

/**
 * @param {object} deps
 * @param {object} deps.localPrService
 * @param {(options: {repository: string|null}) => Promise<object>} deps.publishPending
 * @param {() => Promise<object>} deps.pushHandoffLedger 台帳の口を返す (初回に開く)。
 * @returns {(request, response, url) => Promise<boolean>} 扱った要求なら true。
 */
export function createCliApiHandler({ localPrService, publishPending, pushHandoffLedger }) {
  const store = () => localPrService.store;
  const handlers = {
    async pullRequestByNumber(request, response, [value]) {
      const number = Number(decodeURIComponent(value));
      if (!Number.isInteger(number) || number < 1) {
        sendJson(response, 400, { error: `'${value}' is not a local PR number.` });
        return;
      }
      const listed = (await localPrService.listPullRequests())
        .find((candidate) => candidate.number === number);
      // 一覧の記録は解析結果を持たない。 単一 PR は全体を読み直して返す。
      const pullRequest = listed ? await localPrService.getPullRequest(listed.id) : null;
      if (!pullRequest) {
        notFound(response, `Local PR #${number} was`);
        return;
      }
      sendJson(response, 200, { pullRequest });
    },
    async bypassMerge(request, response, [id]) {
      const { reason, deferPush } = validateBypassMerge(await readJsonBody(request));
      // 実行者は CLI に固定する。 UI と Concordia はこの経路を呼ばない。
      const pullRequest = await localPrService.mergePullRequest(decodeURIComponent(id), {
        bypass: { reason, actor: "cli" },
        ...(deferPush ? { deferPush: true } : {}),
      });
      sendJson(response, 200, { pullRequest });
    },
    // 止まったまま running の審査を打ち切って投げ直すのは人の判断。 一般の retry
    // (`/retry`) は force を受け付けないので、CLI の `pr retry --force` 専用の経路にする。
    async forceRetry(request, response, [id]) {
      const { fastLane } = validateForceRetry(await readJsonBody(request, { optional: true }));
      const pullRequest = await localPrService.retryPullRequest(decodeURIComponent(id), {
        fastLane,
        force: true,
      });
      sendJson(response, 202, { pullRequest });
    },
    async bypassReviewed(request, response, [id]) {
      const { note } = validateBypassReviewed(await readJsonBody(request, { optional: true }));
      const current = await store().getPullRequest(decodeURIComponent(id));
      if (!current) {
        notFound(response, "Local PR");
        return;
      }
      if (!current.bypassMerge) {
        sendJson(response, 409, { error: `Local PR #${current.number} was not bypass-merged.` });
        return;
      }
      const pullRequest = await store().updatePullRequest(current.id, {
        bypassMerge: {
          ...current.bypassMerge,
          reviewedAfterRecovery: true,
          reviewedAt: new Date().toISOString(),
          reviewNote: note,
        },
      });
      sendJson(response, 200, { pullRequest });
    },
    async repositoryWorkflow(request, response, [name]) {
      const { workflow } = validateWorkflowChange(await readJsonBody(request));
      const repository = await store().updateRepositoryWorkflow(decodeURIComponent(name), workflow);
      if (!repository) {
        notFound(response, `Repository '${decodeURIComponent(name)}' was`);
        return;
      }
      sendJson(response, 200, { repository });
    },
    async pushGuard(request, response, [name]) {
      const pushGuard = validatePushGuardRecord(
        await readJsonBody(request, { maxBytes: PUSH_GUARD_BODY_BYTES }),
      );
      const registered = await registeredRepository(localPrService, decodeURIComponent(name));
      if (!registered) {
        notFound(response, "Repository");
        return;
      }
      const repository = await store().updatePushGuard(registered.repository, pushGuard);
      sendJson(response, 200, { repository });
    },
    async publishPending(request, response) {
      const { repository } = validatePublishPending(await readJsonBody(request, { optional: true }));
      sendJson(response, 200, { summary: await publishPending({ repository }) });
    },
    async sweep(request, response) {
      sendJson(response, 200, { summary: await localPrService.sweepAutoMerge() });
    },
    async createHandoff(request, response) {
      const { handoff, sessionId, digest, now } = validateHandoffCreation(
        await readJsonBody(request, { maxBytes: HANDOFF_BODY_BYTES }),
      );
      const ledger = await pushHandoffLedger();
      sendJson(response, 200, { created: await ledger.create(handoff, sessionId, digest, now) });
    },
    async findHandoff(request, response, [id]) {
      const handoff = await (await pushHandoffLedger()).find(decodeURIComponent(id));
      if (!handoff) {
        notFound(response, "Push handoff");
        return;
      }
      sendJson(response, 200, { handoff });
    },
    async transitionHandoff(request, response, [id]) {
      const { from, to, detail, now } = validateHandoffTransition(
        await readJsonBody(request, { maxBytes: HANDOFF_BODY_BYTES }),
      );
      try {
        await (await pushHandoffLedger()).transition(decodeURIComponent(id), from, to, detail, now);
      } catch (error) {
        if (error instanceof HandoffTransitionConflictError) {
          sendJson(response, 409, { error: error.message });
          return;
        }
        throw error;
      }
      sendJson(response, 200, { transitioned: true });
    },
  };

  return async (request, response, url) => {
    for (const [method, pattern, name] of ROUTES) {
      if (request.method !== method) continue;
      const match = pattern.exec(url.pathname);
      if (!match) continue;
      await handlers[name](request, response, match.slice(1));
      return true;
    }
    return false;
  };
}
