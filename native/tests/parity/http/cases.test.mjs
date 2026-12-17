// Extra requests for the HTTP parity run. They assert nothing themselves: the parity
// recorder replays every request against the native server and compares the answers.
// They cover the routes and error paths the project's own tests leave out.

import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { writeWorkflowToken } from "../../../../src/config.mjs";
import { QuizRequestError } from "../../../../src/quiz-service.mjs";
import { createRequestHandler } from "../../../../src/server.mjs";
import { createUiRequestHandler } from "../../../../src/ui-server.mjs";
import { removeFixture } from "../../../../test/helpers/fixture-cleanup.mjs";

const SESSION = "ui-session-token";

function request({ method = "GET", url = "/", headers = {}, body = "", remote = "127.0.0.1" } = {}) {
  return {
    method,
    url,
    socket: { remoteAddress: remote },
    headers: { host: "127.0.0.1:4240", ...headers },
    async *[Symbol.asyncIterator]() {
      if (body) yield Buffer.from(body, "utf8");
    },
  };
}

function response() {
  return { status: 0, body: "", writeHead(status) { this.status = status; }, end(body = "") { this.body = body; } };
}

function fixture({ token = true } = {}) {
  const directory = mkdtempSync(join(tmpdir(), "revisor-http-parity-"));
  const env = {
    REVISOR_CONFIG_PATH: join(directory, "config.json"),
    REVISOR_KEY_PATH: join(directory, "config.key"),
  };
  if (token) writeWorkflowToken("workflow-token", env);
  return { directory, env };
}

const pullRequests = [
  {
    id: "pr-open", number: 1, repository: "Example/Tool", title: "開いている PR", status: "open",
    checkStatus: "queued", reviewLane: "standard", headSha: "a".repeat(40), body: "本文",
    createdAt: "2026-08-13T00:00:00.000Z", updatedAt: "2026-08-13T00:01:00.000Z",
  },
  {
    id: "pr-merged", number: 2, repository: "Example/Tool", title: "マージ済み", status: "merged",
    checkStatus: "test_ok", mergeCommitSha: "b".repeat(40), deferredPublishReason: "github unavailable",
    publication: { state: "deferred" }, reviewReport: { version: 2, entries: [] },
    createdAt: "2026-08-12T00:00:00.000Z", updatedAt: "2026-08-12T00:01:00.000Z",
  },
  {
    id: "pr-closed", number: 3, repository: "Example/Other", title: "閉じた PR", status: "closed",
    checkStatus: "failed", createdAt: "2026-08-11T00:00:00.000Z", updatedAt: "2026-08-11T00:01:00.000Z",
  },
];

const repository = { id: "repo-1", repository: "Example/Tool", rootPath: "/srv/example-tool", baseRef: "main" };

function conflict(message) {
  return Object.assign(new Error(message), { status: 409, body: { error: message, code: "conflict" } });
}

function services({ quiz = true, diffs = true, workers = true } = {}) {
  return {
    queue: { state: async () => ({ pending: 1, running: [] }) },
    reviewWorkers: workers
      ? { state: async () => ({ queues: [{ name: "standard", size: 1 }] }), progress: async () => ({ "pr-open": "tests" }) }
      : null,
    pullRequestDiffs: diffs
      ? {
        files: async (id) => ({ id, files: [{ path: "src/a.mjs", added: 1, removed: 0 }] }),
        fileDiff: async (id, path) => {
          if (path === null) throw new Error("path is required.");
          return { id, path, diff: "@@ -1 +1 @@\n-a\n+b\n" };
        },
      }
      : null,
    localPrService: {
      store: { listRepositories: () => [repository], listPullRequests: () => pullRequests },
      listRepositories: async () => [repository],
      getRepository: async (id) => (id === repository.id || id === repository.repository ? repository : null),
      registerRepository: async (input) => ({ id: "repo-2", ...input }),
      listPullRequests: async () => pullRequests,
      readReviewReports: async (ids) => new Map(ids.map((id) => [id, { version: 2, entries: [{ id: "stage:tests" }] }])),
      submitPullRequest: async (input) => ({ id: "pr-new", number: 4, ...input }),
      recordExternalVerification: async (id, verification) => ({ id, externalVerification: verification }),
      testWorkflowProducts: async () => [{ product: "Example/Tool", cases: 2 }],
      getPullRequest: async (id) => pullRequests.find((pullRequest) => pullRequest.id === id) ?? null,
      mergePullRequest: async (id, options) => {
        if (id === "pr-conflict") throw conflict("Merge is blocked.");
        if (id === "pr-plain") throw Object.assign(new Error("No such PR."), { status: 404 });
        return { id, status: "merged", options: options ?? null };
      },
      closePullRequest: async (id, options) => ({ id, status: "closed", ...options }),
      retryPullRequest: async (id, options) => ({ id, checkStatus: "queued", ...options }),
      promotePullRequest: async (id, options) => ({ id, reviewLane: "fast", ...options }),
      updateRepositoryNotify: async (name, notify) => ({ ...repository, repository: name, notify }),
    },
    releaseService: {
      listProjects: async () => [{ repository: "Example/Tool", version: "1.2.0" }],
      initialize: async (name, version) => {
        if (name === "Example/Missing") throw new Error("Repository is not managed.");
        return { repository: name, version };
      },
      release: async (name, input) => {
        if (name === "Example/Changed") throw new Error("Version changed while releasing.");
        if (name === "Example/Broken") throw new Error("git tag failed");
        return { repository: name, tag: "v1.3.0", ...input };
      },
      releaseState: async (name) => ({ repository: name, current: "1.2.0", pending: 1 }),
    },
    quizService: quiz
      ? {
        list: ({ kind, limit }) => [{ id: "review-q1", kind: kind ?? "review", limit: limit ?? null }],
        requestDaily: async ({ date, repository: name }) => ({ created: date !== null, date, repository: name }),
        sweepMerged: async () => ({ queued: 2 }),
        retry: (id) => {
          if (id === "review-gone") throw new QuizRequestError(404, "Quiz not found.");
          return { id, state: "queued" };
        },
        submitAttempt: (id, body) => {
          if (body?.explode) throw new Error("database is locked");
          return { id, correct: body?.answer === 1 };
        },
        get: (id) => ({ id, questions: [] }),
      }
      : null,
  };
}

async function send(handle, options) {
  await handle(request(options), response());
}

test("UI routes answer like the Node handler", async () => {
  const state = fixture();
  try {
    const handle = createUiRequestHandler({ env: state.env, sessionToken: SESSION, ...services() });
    const session = { "x-revisor-session": SESSION };
    const json = { ...session, "content-type": "application/json" };
    for (const url of ["/", "/dashboard", "/releases", "/settings", "/quizzes"]) await send(handle, { url });
    await send(handle, { url: "/api/jobs", headers: { host: "evil.example" } });
    await send(handle, { url: "/api/jobs" });
    await send(handle, { url: "/api/jobs", headers: { "x-revisor-session": "wrong" } });
    for (const url of [
      "/api/settings", "/api/jobs", "/api/review-work", "/api/repositories", "/api/releases",
      "/api/local-prs", "/api/local-prs?view=summary", "/api/local-prs?state=open", "/api/local-prs?state=merged&view=summary",
      "/api/local-prs?include=reviewReport", "/api/local-prs?view=compact", "/api/local-prs?include=diff",
      "/api/test-workflow", "/api/local-prs/pr-open/files", "/api/local-prs/pr-open/diff?path=src%2Fa.mjs",
      "/api/local-prs/pr-open/diff", "/api/local-prs/pr-open", "/api/local-prs/pr-none", "/api/local-prs/pr%2Fodd",
      "/api/nothing-here", "/api/local-prs/%E0%A4%A",
    ]) await send(handle, { url, headers: session });
    await send(handle, { method: "PUT", url: "/api/settings", headers: json, body: '{"allowedHosts":["a.example"]}' });
    await send(handle, { method: "PUT", url: "/api/settings", headers: json, body: '{"anatomiaFolder":"/nonexistent/anatomia"}' });
    await send(handle, { method: "PUT", url: "/api/settings", headers: json, body: "{" });
    await send(handle, { method: "PUT", url: "/api/settings", headers: json, body: '{"mergeRepositoriesRoot":"relative/merge"}' });
    await send(handle, { method: "PUT", url: "/api/settings", headers: json, body: '{"mergeRepositoriesRoot":"  /srv/merge-repositories  "}' });
    await send(handle, { method: "PUT", url: "/api/settings", headers: json, body: '{"mergeRepositoriesRoot":""}' });
    await send(handle, { method: "PUT", url: "/api/settings/allowed-hosts", headers: json, body: '{"allowedHosts":["tool.example"]}' });
    await send(handle, { url: "/api/settings", headers: { ...session, host: "tool.example" } });
    await send(handle, { method: "PUT", url: "/api/settings/allowed-hosts", headers: json, body: '{"allowedHosts":"x"}' });
    await send(handle, { method: "POST", url: "/api/releases/Example%2FTool/initialize", headers: json, body: "{}" });
    await send(handle, { method: "POST", url: "/api/releases/Example%2FTool/initialize", headers: json, body: '{"confirm":true,"version":"1.0.0"}' });
    await send(handle, { method: "POST", url: "/api/releases/Example%2FMissing/initialize", headers: json, body: '{"confirm":true,"version":"1.0.0"}' });
    await send(handle, { method: "POST", url: "/api/releases/Example%2FTool/publish", headers: json, body: '{"confirm":true,"kind":"minor","githubRelease":false}' });
    await send(handle, { method: "POST", url: "/api/releases/Example%2FTool/publish", headers: json, body: '{"confirm":true,"kind":"patch"}' });
    await send(handle, { method: "POST", url: "/api/releases/Example%2FChanged/publish", headers: json, body: '{"confirm":true,"kind":"major","githubRelease":true,"title":" 題 ","notes":"メモ"}' });
    await send(handle, { method: "POST", url: "/api/repositories", headers: json, body: '{"repository":"Example/Tool","root_path":"relative"}' });
    await send(handle, { method: "POST", url: "/api/repositories", headers: json, body: '{"repository":"Example/Tool","root_path":"/srv/example-tool","test_cases":[]}' });
    await send(handle, { method: "POST", url: "/api/local-prs", headers: json, body: '{"repository":"bad repo"}' });
    await send(handle, { method: "POST", url: "/api/local-prs", headers: json, body: "[]" });
    await send(handle, { method: "POST", url: "/api/local-prs/pr-open/verification", headers: json, body: '{"source":"augur"}' });
    await send(handle, {
      method: "POST", url: "/api/local-prs/pr-open/verification", headers: json,
      body: JSON.stringify({ source: "augur", headSha: "A".repeat(40), decision: "accept", at: "2026-08-13T00:00:00Z",
        summary: { total: 3, passed: 3, failed: 0, skipped: 0, error: 0 } }),
    });
    await send(handle, { method: "POST", url: "/api/local-prs/pr-open/merge", headers: session });
    await send(handle, { method: "POST", url: "/api/local-prs/pr-conflict/merge", headers: session });
    await send(handle, { method: "POST", url: "/api/local-prs/pr-plain/merge", headers: session });
    await send(handle, { method: "POST", url: "/api/local-prs/pr-open/close", headers: json, body: '{"reason":"不要"}' });
    await send(handle, { method: "POST", url: "/api/local-prs/pr-open/close", headers: session, body: "not json" });
    await send(handle, { method: "POST", url: "/api/local-prs/pr-open/retry", headers: session });
    await send(handle, { method: "POST", url: "/api/local-prs/pr-open/retry", headers: json, body: '{"fast_lane":true}' });
    await send(handle, { method: "POST", url: "/api/local-prs/pr-open/retry", headers: json, body: '"text"' });
    await send(handle, { method: "POST", url: "/api/local-prs/pr-open/fast-lane", headers: session });
    await send(handle, { method: "DELETE", url: "/api/local-prs/pr-open", headers: session });
  } finally {
    removeFixture(state.directory);
  }
});

test("UI routes without optional services", async () => {
  const state = fixture();
  try {
    const handle = createUiRequestHandler({
      env: state.env, sessionToken: SESSION, ...services({ quiz: false, diffs: false, workers: false }),
    });
    const session = { "x-revisor-session": SESSION };
    for (const url of ["/api/review-work", "/api/local-prs/pr-open/files", "/api/local-prs/pr-open/diff?path=a", "/api/quizzes"]) {
      await send(handle, { url, headers: session });
    }
  } finally {
    removeFixture(state.directory);
  }
});

test("quiz routes under both prefixes", async () => {
  const state = fixture();
  try {
    const ui = createUiRequestHandler({ env: state.env, sessionToken: SESSION, ...services() });
    const api = createRequestHandler({ env: state.env, sessionToken: SESSION, ...services() });
    const plans = [
      [ui, "/api/quizzes", { "x-revisor-session": SESSION }],
      [api, "/v1/quizzes", { authorization: "Bearer workflow-token" }],
    ];
    for (const [handle, prefix, auth] of plans) {
      const json = { ...auth, "content-type": "application/json" };
      for (const query of ["", "?kind=review", "?limit=3", "?limit=x", "?kind=&limit=0"]) {
        await send(handle, { url: prefix + query, headers: auth });
      }
      await send(handle, { method: "POST", url: `${prefix}/daily`, headers: auth });
      await send(handle, { method: "POST", url: `${prefix}/daily`, headers: json, body: '{"date":"2026-08-13","repository":"Example/Tool"}' });
      await send(handle, { method: "POST", url: `${prefix}/daily`, headers: json, body: "{" });
      await send(handle, { method: "POST", url: `${prefix}/sweep`, headers: auth });
      await send(handle, { method: "POST", url: `${prefix}/review-q1/retry`, headers: auth });
      await send(handle, { method: "POST", url: `${prefix}/review-gone/retry`, headers: auth });
      await send(handle, { method: "POST", url: `${prefix}/review-q1/attempts`, headers: json, body: '{"answer":1}' });
      await send(handle, { method: "POST", url: `${prefix}/review-q1/attempts`, headers: json, body: '{"explode":true}' });
      await send(handle, { method: "POST", url: `${prefix}/review-q1/attempts`, headers: json, body: "nope" });
      await send(handle, { url: `${prefix}/review-q1`, headers: auth });
      await send(handle, { url: `${prefix}/Bad-id`, headers: auth });
      await send(handle, { method: "DELETE", url: `${prefix}/review-q1`, headers: auth });
    }
  } finally {
    removeFixture(state.directory);
  }
});

test("API authentication and routes", async () => {
  const state = fixture();
  const bare = fixture({ token: false });
  try {
    const handle = createRequestHandler({ env: state.env, sessionToken: SESSION, ...services() });
    const auth = { authorization: "Bearer workflow-token" };
    const json = { ...auth, "content-type": "application/json" };
    await send(handle, { url: "/v1/local-prs", remote: "10.0.0.8" });
    await send(handle, { url: "/v1/local-prs", remote: "::ffff:127.0.0.1" });
    await send(handle, { url: "/v1/local-prs", headers: { host: "tool.example" } });
    await send(handle, { url: "/v1/local-prs", headers: { host: "tool.example", authorization: "Bearer nope" } });
    await send(handle, { url: "/v1/local-prs", headers: { host: "tool.example", "x-pr-gate-token": "workflow-token" } });
    await send(handle, { url: "/v1/local-prs", headers: { host: "localhost:4240", authorization: "bearer workflow-token" } });
    await send(handle, { method: "POST", url: "/v1/local-prs/pr-open/merge" });
    await send(handle, { method: "POST", url: "/v1/local-prs/pr-open/merge", headers: { authorization: "Basic d29yaw==" } });
    for (const url of [
      "/v1/repositories", "/v1/test-workflow", "/v1/review-work", "/v1/local-prs?view=summary&state=closed",
      "/v1/repositories/repo-1/release-state", "/v1/repositories/repo-9/release-state", "/v1/nothing",
    ]) await send(handle, { url, headers: auth });
    await send(handle, { method: "POST", url: "/v1/local-prs/pr-open/merge", headers: json, body: '{"defer_push":true}' });
    await send(handle, { method: "POST", url: "/v1/local-prs/pr-open/merge", headers: json, body: '{"defer_push":"yes"}' });
    await send(handle, { method: "POST", url: "/v1/local-prs/pr-conflict/merge", headers: auth });
    await send(handle, { method: "POST", url: "/v1/local-prs/pr-open/close", headers: json, body: '{"reason":7}' });
    await send(handle, { method: "POST", url: "/v1/local-prs/pr-open/retry", headers: json, body: '{"session_id":"session-a","fast_lane":true}' });
    await send(handle, { method: "POST", url: "/v1/local-prs/pr-open/retry", headers: json, body: '{"session_id":"  "}' });
    await send(handle, { method: "POST", url: "/v1/local-prs/pr-open/fast-lane", headers: json, body: '{"session_id":"session-a"}' });
    await send(handle, { method: "POST", url: "/v1/repositories/repo-1/releases", headers: json, body: '{"confirm":true,"kind":"minor","githubRelease":false}' });
    await send(handle, { method: "POST", url: "/v1/repositories/repo-1/releases", headers: json, body: "{}" });
    await send(handle, { method: "POST", url: "/v1/repositories/repo-9/releases", headers: json, body: "{}" });
    await send(handle, { method: "PATCH", url: "/v1/repositories/repo-1/notify", headers: json, body: '{"notify":{"merged":["concordia"]}}' });
    await send(handle, { method: "PATCH", url: "/v1/repositories/repo-1/notify", headers: json, body: '{"notify":{"exploded":["concordia"]}}' });
    await send(handle, { method: "POST", url: "/v1/local-prs", headers: json, body: '{"repository":"Example/Tool","title":"x"}' });
    await send(handle, { method: "POST", url: "/v1/repositories", headers: json, body: "null" });

    const releases = createRequestHandler({
      env: state.env, sessionToken: SESSION, ...services(),
      localPrService: {
        ...services().localPrService,
        getRepository: async (id) => ({ ...repository, id, repository: id.replace("-", "/") }),
      },
    });
    for (const id of ["Example-Changed", "Example-Broken"]) {
      await send(releases, {
        method: "POST", url: `/v1/repositories/${id}/releases`, headers: json,
        body: '{"confirm":true,"kind":"minor","githubRelease":false}',
      });
    }

    const unconfigured = createRequestHandler({ env: bare.env, sessionToken: SESSION, ...services() });
    await send(unconfigured, { method: "POST", url: "/v1/local-prs/pr-open/merge", headers: auth });
    await send(unconfigured, { url: "/v1/local-prs" });
  } finally {
    removeFixture(state.directory);
    removeFixture(bare.directory);
  }
});
