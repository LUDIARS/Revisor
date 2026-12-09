import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { mkdtempSync, writeFileSync } from "node:fs";
import { createServer } from "node:http";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { writeWorkflowToken } from "../src/config.mjs";
import { ApiPushHandoffLedger } from "../src/push-handoff-api-ledger.mjs";
import { guardMainPush } from "../src/push-guard.mjs";
import { PushHandoffStore } from "../src/push-handoff-store.mjs";
import { createRevisorApiClient } from "../src/revisor-api-client.mjs";
import { ApiRepositoryRegistry } from "../src/revisor-api-repositories.mjs";
import { createRequestHandler } from "../src/server.mjs";
import { LocalPrStore } from "../src/state-store.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

// CLI・hook のための API (src/server-cli-api.mjs、spec/feature/db-access-boundary.md)。
// 本物の HTTP サーバに createRequestHandler を載せ、CLI 側の口 (API client と adapter) から
// 呼んで、状態 DB へ届くことを確かめる。

const TOKEN = "workflow-token";

function fixture() {
  const directory = mkdtempSync(join(tmpdir(), "revisor-cli-api-"));
  const env = {
    REVISOR_CONFIG_PATH: join(directory, "config.json"),
    REVISOR_KEY_PATH: join(directory, "config.key"),
  };
  writeWorkflowToken(TOKEN, env);
  return { directory, env, dbPath: join(directory, "revisor.db") };
}

async function listen(t, handler) {
  const server = createServer(handler);
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  t.after(() => new Promise((resolve) => {
    server.closeAllConnections?.();
    server.close(resolve);
  }));
  return server.address().port;
}

// サーバの中の localPrService の、ここで使う部分だけ。 記録は本物の状態 DB に置く。
function service(store, calls = []) {
  return {
    store,
    listRepositories: () => store.listRepositories(),
    listPullRequests: async () => store.listPullRequests(),
    getPullRequest: (id) => store.getPullRequest(id),
    async mergePullRequest(id, options) {
      calls.push({ op: "merge", id, options });
      return { ...(await store.getPullRequest(id)), status: "merged" };
    },
    async retryPullRequest(id, options) {
      calls.push({ op: "retry", id, options });
      return store.getPullRequest(id);
    },
    async sweepAutoMerge() {
      calls.push({ op: "sweep" });
      return { attempted: 0, merged: 0, failed: 0 };
    },
  };
}

async function start(t, { withPullRequest = false } = {}) {
  const state = fixture();
  t.after(() => removeFixture(state.directory));
  const store = new LocalPrStore({ path: state.dbPath });
  t.after(() => store.close());
  await store.registerRepository({
    repository: "LUDIARS/Product",
    rootPath: join(state.directory, "Product"),
    baseRef: "main",
    testCases: [],
  });
  let pullRequest = null;
  if (withPullRequest) {
    pullRequest = await store.createPullRequest({
      repository: "LUDIARS/Product",
      title: "境界",
      status: "merged",
      checkStatus: "test_ok",
      headRef: "feat/x",
      bypassMerge: { reason: "outage", at: "2026-12-01T00:00:00.000Z", actor: "cli" },
    });
  }
  let ledger = null;
  t.after(async () => (await ledger)?.close());
  const calls = [];
  const published = [];
  const handler = createRequestHandler({
    env: state.env,
    sessionToken: "ui-token",
    queue: { state: async () => ({ queued: 0, running: 0, jobs: [] }) },
    localPrService: service(store, calls),
    publishPending: async (options) => {
      published.push(options);
      return { pending: 0, published: 0, skipped: 0, failed: 0, entries: [] };
    },
    pushHandoffLedger: () => {
      ledger ??= PushHandoffStore.open(state.dbPath);
      return ledger;
    },
  });
  const port = await listen(t, handler);
  const env = { ...state.env, REVISOR_PORT: String(port) };
  return { ...state, env, port, store, pullRequest, calls, published, api: createRevisorApiClient({ env }) };
}

test("looks up a PR by number and runs the CLI-only merge and retry routes on the server", async (t) => {
  const server = await start(t, { withPullRequest: true });
  const { pullRequest } = await server.api.get(`/v1/local-prs/number/${server.pullRequest.number}`);
  assert.equal(pullRequest.id, server.pullRequest.id);
  await assert.rejects(server.api.get("/v1/local-prs/number/999"), (error) => error.status === 404);

  await server.api.post(`/v1/local-prs/${pullRequest.id}/bypass-merge`, { reason: "停止中の復旧", defer_push: true });
  await server.api.post(`/v1/local-prs/${pullRequest.id}/merge`, { defer_push: true });
  await server.api.post(`/v1/local-prs/${pullRequest.id}/merge`);
  await server.api.post(`/v1/local-prs/${pullRequest.id}/force-retry`, { fast_lane: true });
  await server.api.post(`/v1/local-prs/${pullRequest.id}/retry`, { force: true });
  assert.deepEqual(server.calls, [
    { op: "merge", id: pullRequest.id, options: { bypass: { reason: "停止中の復旧", actor: "cli" }, deferPush: true } },
    { op: "merge", id: pullRequest.id, options: { deferPush: true } },
    { op: "merge", id: pullRequest.id, options: undefined },
    { op: "retry", id: pullRequest.id, options: { fastLane: true, force: true } },
    // 一般の retry は force を受け付けない。
    { op: "retry", id: pullRequest.id, options: { fastLane: false } },
  ]);
  await assert.rejects(
    server.api.post(`/v1/local-prs/${pullRequest.id}/bypass-merge`, { reason: " " }),
    (error) => error.status === 400 && /reason/.test(error.message),
  );
});

test("records the follow-up review of a bypass merge and the workflow of a repository", async (t) => {
  const server = await start(t, { withPullRequest: true });
  const { pullRequest } = await server.api.post(
    `/v1/local-prs/${server.pullRequest.id}/bypass-reviewed`,
    { note: "確認済み" },
  );
  assert.equal(pullRequest.bypassMerge.reviewedAfterRecovery, true);
  assert.equal((await server.store.getPullRequest(server.pullRequest.id)).bypassMerge.reviewNote, "確認済み");

  const { repository } = await server.api.patch(
    `/v1/repositories/${encodeURIComponent("LUDIARS/Product")}/workflow`,
    { workflow: "github" },
  );
  assert.equal(repository.workflow, "github");
  await assert.rejects(
    server.api.patch(`/v1/repositories/${encodeURIComponent("LUDIARS/Absent")}/workflow`, { workflow: "github" }),
    (error) => error.status === 404,
  );
  await assert.rejects(
    server.api.patch(`/v1/repositories/${encodeURIComponent("LUDIARS/Product")}/workflow`, { workflow: "gitub" }),
    (error) => error.status === 400,
  );
});

test("runs the sweep and the pending publication on the server", async (t) => {
  const server = await start(t);
  assert.deepEqual((await server.api.post("/v1/sweep")).summary, { attempted: 0, merged: 0, failed: 0 });
  await server.api.post("/v1/publish-pending", { repository: "LUDIARS/Product" });
  await server.api.post("/v1/publish-pending");
  assert.deepEqual(server.published, [{ repository: "LUDIARS/Product" }, { repository: null }]);
});

test("refuses CLI routes without the workflow token, including reads of the handoff ledger", async (t) => {
  const server = await start(t);
  const anonymous = createRevisorApiClient({ env: server.env, authorize: () => ({}) });
  await assert.rejects(anonymous.post("/v1/sweep"), (error) => error.status === 401);
  await assert.rejects(anonymous.get("/v1/push-handoffs/operation"), (error) => error.status === 401);
  assert.deepEqual(server.calls, []);
});

test("the push handoff ledger over the API keeps the single-attempt rule of the DB ledger", async (t) => {
  const server = await start(t);
  const ledger = new ApiPushHandoffLedger({ api: server.api });
  assert.equal(await ledger.find("operation"), null);
  assert.equal(await ledger.create({ id: "operation", reason: "replace" }, "session", "digest", "2026-12-09T00:00:00.000Z"), true);
  assert.equal(await ledger.create({ id: "operation", reason: "other" }, "other", "different", "2026-12-09T00:00:01.000Z"), false);
  await ledger.transition("operation", "awaiting_approval", "approved", { approvedAt: 1 }, "2026-12-09T00:01:00.000Z");
  await assert.rejects(
    ledger.transition("operation", "awaiting_approval", "attempting", {}, "2026-12-09T00:02:00.000Z"),
    /Handoff ownership changed; refusing publication/,
  );
  const row = await ledger.find("operation");
  assert.equal(row.status, "approved");
  assert.equal(row.digest, "digest");
  assert.deepEqual(row.detail, { approvedAt: 1 });
  await assert.rejects(
    ledger.transition("operation", "approved", "done", {}, "2026-12-09T00:03:00.000Z"),
    (error) => error.status === 400,
  );
});

function git(repoPath, ...args) {
  const result = spawnSync("git", ["-c", "core.hooksPath=", "-C", repoPath, ...args], {
    encoding: "utf8",
    windowsHide: true,
  });
  if (result.status !== 0) throw new Error(result.stderr || result.stdout);
  return result.stdout.trim();
}

test("the push guard reads the registration and records its verdict through the server", async (t) => {
  const server = await start(t);
  const repoPath = join(server.directory, "Product");
  const init = spawnSync("git", ["init", "-q", "-b", "main", repoPath], { encoding: "utf8", windowsHide: true });
  if (init.status !== 0) throw new Error(init.stderr);
  git(repoPath, "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "--allow-empty", "-m", "base");
  writeFileSync(join(repoPath, "a.txt"), "a\n");
  const sha = git(repoPath, "rev-parse", "HEAD");
  // store を渡さない: 既定の口 (サーバの API) を通る。
  const result = await guardMainPush({
    repoPath,
    env: server.env,
    authorizedPublication: false,
    authorizedBranchPublication: false,
    input: `refs/heads/feat ${sha} refs/heads/feat ${"0".repeat(40)}\n`,
  });
  assert.equal(result.allowed, false);
  assert.deepEqual(result.blockedRefs, ["refs/heads/feat"]);
  const recorded = (await server.store.getRepository("LUDIARS/Product")).pushGuard;
  assert.equal(recorded.status, "branch_push_blocked");
  assert.deepEqual(recorded.blockedRefs, ["refs/heads/feat"]);

  const registry = new ApiRepositoryRegistry({ api: server.api });
  assert.equal((await registry.findRepositoryByPath(`${repoPath.toUpperCase()}/`)).repository, "LUDIARS/Product");
  assert.equal((await registry.getRepository("ludiars/product")).repository, "LUDIARS/Product");
  assert.equal(await registry.findRepositoryByPath(join(server.directory, "Other")), null);
  await assert.rejects(
    registry.updatePushGuard("LUDIARS/Product", { status: "maybe", checkedAt: "x", scannedAddedLines: 0, findings: [] }),
    (error) => error.status === 400,
  );
});

test("the push guard fails closed when the server cannot be reached", async (t) => {
  const state = fixture();
  t.after(() => removeFixture(state.directory));
  const closed = createServer();
  await new Promise((resolve) => closed.listen(0, "127.0.0.1", resolve));
  const port = closed.address().port;
  await new Promise((resolve) => closed.close(resolve));
  await assert.rejects(
    guardMainPush({ repoPath: state.directory, env: { ...state.env, REVISOR_PORT: String(port) }, input: "" }),
    /に届きません/,
  );
});
