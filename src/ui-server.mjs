import { handleQuizRequest } from "./quiz-http.mjs";
import { renderQuizPage } from "./ui-quiz-page.mjs";
import {
  hasWorkflowToken,
  hasGitHubAppCredentials,
  readAllowedHosts,
  readSettings,
  resolveToolFolder,
  writeAllowedHosts,
  writeWorkflowToken,
  writeGitHubAppCredentials,
  removeGitHubAppCredentials,
  writeSettings,
} from "./config.mjs";
import { resolveAnatomiaCli } from "./anatomia.mjs";
import { resolveOwnVersion } from "./own-version.mjs";
import { deferredPublications } from "./publication-state.mjs";
import {
  validateExternalVerification,
  validatePullRequestSubmission,
  validateRepositoryRegistration,
  validateReviewRetry,
} from "./local-contracts.mjs";
import {
  validateManualRelease,
  validateVersionInitialization,
} from "./release-contracts.mjs";
import { renderDashboardPage } from "./ui-dashboard-page.mjs";
import { renderPrBoardPage } from "./ui-pr-board-page.mjs";
import { renderReleasePage } from "./ui-release-page.mjs";
import { renderSettingsPage } from "./ui-settings-page.mjs";
import { isAllowedHost, isAuthorizedSession } from "./ui-security.mjs";
import { LIST_STATES, ListResponseCache, parseListIncludes, renderListResponse } from "./pr-list-cache.mjs";

const PAGES = new Map([
  ["/", renderPrBoardPage],
  ["/dashboard", renderDashboardPage],
  ["/releases", renderReleasePage],
  ["/settings", renderSettingsPage],
  ["/quizzes", renderQuizPage],
]);

const MAX_BODY_BYTES = 64 * 1024;

function send(response, status, contentType, body, headers = {}) {
  response.writeHead(status, {
    "Cache-Control": "no-store",
    "Content-Type": contentType,
    "X-Content-Type-Options": "nosniff",
    "X-Frame-Options": "DENY",
    ...headers,
  });
  response.end(body);
}

export function sendJson(response, status, body) {
  send(response, status, "application/json; charset=utf-8", JSON.stringify(body));
}

export function sendSerializedJson(response, status, body) {
  send(response, status, "application/json; charset=utf-8", body);
}

export async function readJsonBody(request, { optional = false, maxBytes = MAX_BODY_BYTES } = {}) {
  const chunks = [];
  let size = 0;
  for await (const chunk of request) {
    size += chunk.length;
    if (size > maxBytes) throw new Error("Request body is too large.");
    chunks.push(chunk);
  }
  const body = Buffer.concat(chunks).toString("utf8");
  if (optional && body.length === 0) return null;
  try {
    return JSON.parse(body);
  } catch (error) {
    throw new Error("Request body must be valid JSON.", { cause: error });
  }
}

export function createUiRequestHandler({
  env = process.env,
  sessionToken,
  queue,
  reviewWorkers = null,
  pullRequestDiffs = null,
  localPrService,
  releaseService,
  quizService = null,
}) {
  let allowedHosts = readAllowedHosts(env);
  const listBody = new ListResponseCache();
  return async (request, response) => {
    if (!isAllowedHost(request.headers.host, allowedHosts)) {
      sendJson(response, 403, {
        error: "Host is not allowed. Configure it from a loopback address first.",
      });
      return;
    }
    const url = new URL(request.url ?? "/", `http://${request.headers.host}`);
    if (request.method === "GET" && url.pathname === "/health") {
      // `status` は既存の消費者が読んでいるので残し、 AIFormat RULE_SRE §2 の
      // `ok` / `service` / `version` を足す。 version が無いと Excubitor も Revisor 自身も
      // 「走っている版」 を突き合わせられない。
      const contract = { ok: true, service: "revisor", version: resolveOwnVersion(env) };
      try {
        sendJson(response, 200, {
          ...contract,
          status: "ok",
          configured: Boolean(readSettings(env).anatomiaFolder)
            && hasWorkflowToken(env)
            && hasGitHubAppCredentials(env),
        });
      } catch (error) {
        sendJson(response, 503, {
          ...contract,
          ok: false,
          status: "error",
          configured: false,
          error: error instanceof Error ? error.message : "Configuration is unreadable.",
        });
      }
      return;
    }
    const renderRequestedPage = PAGES.get(url.pathname);
    if (request.method === "GET" && renderRequestedPage) {
      send(
        response,
        200,
        "text/html; charset=utf-8",
        renderRequestedPage(sessionToken),
        {
          "Content-Security-Policy": `default-src 'self'; script-src 'nonce-${sessionToken}'; style-src 'unsafe-inline'; connect-src 'self'; frame-ancestors 'none'`,
        },
      );
      return;
    }
    if (!isAuthorizedSession(request.headers, sessionToken)) {
      sendJson(response, 403, { error: "Invalid UI session." });
      return;
    }
    try {
      if (await handleQuizRequest({
        request, response, url, prefix: "/api/quizzes", quizService, sendJson, readJsonBody,
      })) return;
      if (request.method === "GET" && url.pathname === "/api/settings") {
        sendJson(response, 200, {
          settings: readSettings(env),
          allowedHosts,
          workflowTokenConfigured: hasWorkflowToken(env),
          githubAppConfigured: hasGitHubAppCredentials(env),
        });
        return;
      }
      if (request.method === "PUT" && url.pathname === "/api/settings") {
        const body = await readJsonBody(request);
        // Allowed hosts now belong to their own endpoint. Refuse the field here
        // instead of dropping it: this response echoes `allowedHosts`, so a 200
        // would report a host registration that never reached the config.
        if (body.allowedHosts !== undefined) {
          throw new Error(
            "Allowed hosts are saved from PUT /api/settings/allowed-hosts.",
          );
        }
        // Validate the same absolute location that writeSettings persists.
        // Checking the raw relative path here would use the server cwd instead.
        await resolveAnatomiaCli(resolveToolFolder(body.anatomiaFolder, env));
        const settings = writeSettings(body, env);
        if (typeof body.workflowToken === "string" && body.workflowToken.trim()) {
          writeWorkflowToken(body.workflowToken, env);
        }
        if (body.removeGitHubApp === true) {
          removeGitHubAppCredentials(env);
        } else if (
          typeof body.githubAppPrivateKey === "string"
          && body.githubAppPrivateKey.trim()
        ) {
          writeGitHubAppCredentials({
            appId: body.githubAppId,
            privateKey: body.githubAppPrivateKey,
          }, env);
        }
        sendJson(response, 200, {
          settings,
          allowedHosts,
          workflowTokenConfigured: hasWorkflowToken(env),
          githubAppConfigured: hasGitHubAppCredentials(env),
        });
        return;
      }
      // This endpoint stays independent of the initial settings boundary:
      // writeSettings requires a valid Anatomia folder, but a loopback operator
      // may need to allow the external host used to finish that setup remotely.
      if (request.method === "PUT" && url.pathname === "/api/settings/allowed-hosts") {
        const body = await readJsonBody(request);
        allowedHosts = writeAllowedHosts(body.allowedHosts, env);
        sendJson(response, 200, { allowedHosts });
        return;
      }
      if (request.method === "GET" && url.pathname === "/api/jobs") {
        sendJson(response, 200, await queue.state());
        return;
      }
      if (request.method === "GET" && url.pathname === "/api/review-work") {
        const reviewQueue = await queue.state();
        sendJson(response, 200, {
          reviewQueue,
          workers: await reviewWorkers?.state() ?? { queues: [] },
          // PR ごとの段階の進み (KVS を使うときだけ。 spec/feature/kvs-signals.md)。
          progress: await reviewWorkers?.progress?.(reviewQueue) ?? {},
        });
        return;
      }
      if (request.method === "GET" && url.pathname === "/api/repositories") {
        sendJson(response, 200, {
          repositories: await localPrService.listRepositories(),
        });
        return;
      }
      if (request.method === "GET" && url.pathname === "/api/releases") {
        sendJson(response, 200, {
          projects: await releaseService.listProjects(),
          // GitHub へ未送出のまま残っているマージ。 0 件なら空配列で、画面側は何も出さない。
          pendingPublishes: deferredPublications(await localPrService.listPullRequests()),
        });
        return;
      }
      const initializeRelease = /^\/api\/releases\/([^/]+)\/initialize$/.exec(url.pathname);
      if (request.method === "POST" && initializeRelease) {
        const input = validateVersionInitialization(await readJsonBody(request));
        sendJson(response, 200, {
          project: await releaseService.initialize(
            decodeURIComponent(initializeRelease[1]),
            input.version,
          ),
        });
        return;
      }
      const publishRelease = /^\/api\/releases\/([^/]+)\/publish$/.exec(url.pathname);
      if (request.method === "POST" && publishRelease) {
        sendJson(response, 200, {
          release: await releaseService.release(
            decodeURIComponent(publishRelease[1]),
            validateManualRelease(await readJsonBody(request)),
          ),
        });
        return;
      }
      if (request.method === "POST" && url.pathname === "/api/repositories") {
        sendJson(response, 201, {
          repository: await localPrService.registerRepository(
            validateRepositoryRegistration(await readJsonBody(request)),
          ),
        });
        return;
      }
      if (request.method === "GET" && url.pathname === "/api/local-prs") {
        const view = url.searchParams.get("view") ?? "full";
        const state = url.searchParams.get("state") ?? "all";
        const includes = parseListIncludes(url.searchParams.getAll("include"));
        if ((view !== "full" && view !== "summary") || !LIST_STATES.has(state) || !includes) {
          sendJson(response, 400, {
            error: "view must be full|summary, state must be open|merged|closed|all, and include must be reviewReport.",
          });
          return;
        }
        const { includeReviewReport } = includes;
        const pullRequests = await localPrService.listPullRequests();
        sendSerializedJson(response, 200, await listBody.render(
          pullRequests,
          view + "|" + state + "|" + (includeReviewReport ? "reviewReport" : ""),
          () => renderListResponse(pullRequests, {
            view,
            state,
            includeReviewReport,
            readReviewReports: async (ids) => await localPrService.readReviewReports?.(ids) ?? new Map(),
          }),
        ));
        return;
      }
      if (request.method === "POST" && url.pathname === "/api/local-prs") {
        sendJson(response, 202, {
          pullRequest: await localPrService.submitPullRequest(
            validatePullRequestSubmission(await readJsonBody(request)),
          ),
        });
        return;
      }
      const verification = /^\/api\/local-prs\/([^/]+)\/verification$/.exec(url.pathname);
      if (request.method === "POST" && verification) {
        sendJson(response, 200, {
          pullRequest: await localPrService.recordExternalVerification(
            decodeURIComponent(verification[1]),
            validateExternalVerification(await readJsonBody(request)),
          ),
        });
        return;
      }
      if (request.method === "GET" && url.pathname === "/api/test-workflow") {
        sendJson(response, 200, {
          products: await localPrService.testWorkflowProducts(),
        });
        return;
      }
      const files = /^\/api\/local-prs\/([^/]+)\/files$/.exec(url.pathname);
      if (request.method === "GET" && files) {
        if (!pullRequestDiffs) throw new Error("Pull-request diff reader is unavailable.");
        sendJson(response, 200, await pullRequestDiffs.files(decodeURIComponent(files[1])));
        return;
      }
      const diff = /^\/api\/local-prs\/([^/]+)\/diff$/.exec(url.pathname);
      if (request.method === "GET" && diff) {
        if (!pullRequestDiffs) throw new Error("Pull-request diff reader is unavailable.");
        sendJson(response, 200, await pullRequestDiffs.fileDiff(
          decodeURIComponent(diff[1]),
          url.searchParams.get("path"),
        ));
        return;
      }
      const merge = /^\/api\/local-prs\/([^/]+)\/merge$/.exec(url.pathname);
      if (request.method === "POST" && merge) {
        sendJson(response, 200, {
          pullRequest: await localPrService.mergePullRequest(
            decodeURIComponent(merge[1]),
          ),
        });
        return;
      }
      const close = /^\/api\/local-prs\/([^/]+)\/close$/.exec(url.pathname);
      if (request.method === "POST" && close) {
        const body = await readJsonBody(request).catch(() => null);
        sendJson(response, 200, {
          pullRequest: await localPrService.closePullRequest(decodeURIComponent(close[1]), {
            reason: typeof body?.reason === "string" ? body.reason : null,
          }),
        });
        return;
      }
      const retry = /^\/api\/local-prs\/([^/]+)\/retry$/.exec(url.pathname);
      if (request.method === "POST" && retry) {
        const retryOptions = validateReviewRetry(
          await readJsonBody(request, { optional: true }),
        );
        sendJson(response, 202, {
          pullRequest: await localPrService.retryPullRequest(
            decodeURIComponent(retry[1]),
            retryOptions,
          ),
        });
        return;
      }
      const fastLane = /^\/api\/local-prs\/([^/]+)\/fast-lane$/.exec(url.pathname);
      if (request.method === "POST" && fastLane) {
        sendJson(response, 200, {
          pullRequest: await localPrService.promotePullRequest(
            decodeURIComponent(fastLane[1]),
          ),
        });
        return;
      }
      const detail = /^\/api\/local-prs\/([^/]+)$/.exec(url.pathname);
      if (request.method === "GET" && detail) {
        const pullRequest = await localPrService.getPullRequest(decodeURIComponent(detail[1]));
        if (!pullRequest) {
          sendJson(response, 404, { error: "Local PR was not found." });
          return;
        }
        sendJson(response, 200, { pullRequest });
        return;
      }
      sendJson(response, 404, { error: "Not found." });
    } catch (error) {
      if ((error?.status === 404 || error?.status === 409) && error?.body) {
        sendJson(response, error.status, error.body);
        return;
      }
      sendJson(response, 400, {
        error: error instanceof Error ? error.message : "Request failed.",
      });
    }
  };
}
