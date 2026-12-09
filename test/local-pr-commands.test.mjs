import assert from "node:assert/strict";
import { mkdtempSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { runLocalPrCommand } from "../src/local-pr-commands.mjs";
import { LONG_API_TIMEOUT_MS } from "../src/revisor-api-client.mjs";
import { fakeRevisorApi, notFound } from "./helpers/fake-revisor-api.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

// CLI は状態 DB を開かず、Revisor サーバの API を呼ぶ (spec/feature/db-access-boundary.md)。
// ここでは API の代わり (fakeRevisorApi) に何が送られたかを確かめる。

const quiet = { write() {} };

function byNumber(pullRequest) {
  return { [`GET /v1/local-prs/number/${pullRequest.number}`]: () => ({ pullRequest }) };
}

test("repo divergence hides healthy rows but keeps failures that need attention", async () => {
  const writes = [];
  const repositories = [
    { repository: "LUDIARS/Behind", rootPath: "/behind", baseRef: "main" },
    { repository: "LUDIARS/Ahead", rootPath: "/ahead", baseRef: "develop" },
    { repository: "LUDIARS/Broken", rootPath: "/broken", baseRef: "main" },
  ];
  const byRoot = {
    "/behind": { state: "behind", ahead: 0, behind: 2, changedFiles: 1, detail: "behind" },
    "/ahead": { state: "ahead", ahead: 1, behind: 0, changedFiles: 1, detail: "ahead" },
    "/broken": { state: "unknown", ahead: 0, behind: 0, changedFiles: null, detail: "unknown" },
  };
  const inspected = [];

  const code = await runLocalPrCommand(["repo", "divergence", "--json"], {
    stdout: { write(value) { writes.push(value); } },
    createApi: () => fakeRevisorApi({ "GET /v1/repositories": () => ({ repositories }) }),
    async inspectDivergence(input) {
      inspected.push(input);
      return byRoot[input.rootPath];
    },
  });

  assert.equal(code, 0);
  assert.deepEqual(inspected, [
    { rootPath: "/behind", baseRef: "main" },
    { rootPath: "/ahead", baseRef: "develop" },
    { rootPath: "/broken", baseRef: "main" },
  ]);
  assert.deepEqual(JSON.parse(writes.join("")).map((row) => row.repository), [
    "LUDIARS/Behind",
    "LUDIARS/Broken",
  ]);
});

test("repo divergence applies repository filtering before inspection and --all keeps healthy rows", async () => {
  const writes = [];
  const inspected = [];
  const code = await runLocalPrCommand(
    ["repo", "divergence", "--repository", "LUDIARS/Ahead", "--all", "--json"],
    {
      stdout: { write(value) { writes.push(value); } },
      createApi: () => fakeRevisorApi({
        "GET /v1/repositories": () => ({
          repositories: [
            { repository: "LUDIARS/Behind", rootPath: "/behind", baseRef: "main" },
            { repository: "LUDIARS/Ahead", rootPath: "/ahead", baseRef: "develop" },
          ],
        }),
      }),
      async inspectDivergence(input) {
        inspected.push(input);
        return { state: "ahead", ahead: 1, behind: 0, changedFiles: 1, detail: "ahead" };
      },
    },
  );

  assert.equal(code, 0);
  assert.deepEqual(inspected, [{ rootPath: "/ahead", baseRef: "develop" }]);
  assert.deepEqual(JSON.parse(writes.join("")).map((row) => row.repository), ["LUDIARS/Ahead"]);
});

test("lists only recorded checkout sync failures and supports repository filtering", async () => {
  const writes = [];
  const pullRequests = [
    {
      id: "pr-1", number: 1, repository: "LUDIARS/Revisor", status: "merged",
      checkStatus: "test_ok", title: "missing checkout update",
      checkoutSync: { state: "worktree_dirty", detail: "tracked changes remain" },
    },
    {
      id: "pr-2", number: 2, repository: "LUDIARS/Other", status: "merged",
      checkStatus: "test_ok", title: "other repository",
      checkoutSync: { state: "not_fast_forward", detail: "diverged" },
    },
    {
      id: "pr-3", number: 3, repository: "LUDIARS/Revisor", status: "merged",
      checkStatus: "test_ok", title: "legacy success record",
      checkoutSync: { state: "in_sync", detail: "" },
    },
  ];
  const api = fakeRevisorApi({ "GET /v1/local-prs": () => ({ pullRequests }) });

  const code = await runLocalPrCommand(
    ["pr", "unsynced", "--repository", "LUDIARS/Revisor"],
    { stdout: { write(value) { writes.push(value); } }, createApi: () => api },
  );

  assert.equal(code, 0);
  assert.match(writes.join(""), /#1/);
  assert.doesNotMatch(writes.join(""), /#2|#3/);
  // 一覧は解析結果を含まない full の一覧を読む。
  assert.deepEqual(api.calls[0].options, { query: { view: "full" } });
});

test("a following flag cannot satisfy the required bypass reason", async () => {
  const api = fakeRevisorApi();
  await assert.rejects(
    runLocalPrCommand(["pr", "merge", "1", "--bypass", "--reason", "--json"], {
      stdout: quiet,
      createApi: () => api,
    }),
    /requires --reason/,
  );
  assert.deepEqual(api.calls, []);
});

test("closing from the CLI requires a non-empty reason", async () => {
  const api = fakeRevisorApi();
  await assert.rejects(
    runLocalPrCommand(["pr", "close", "1", "--reason", "--json"], {
      stdout: quiet,
      createApi: () => api,
    }),
    /close requires --reason/,
  );
  assert.deepEqual(api.calls, []);
});

test("forwards --force only through the CLI retry command", async () => {
  const pullRequest = {
    id: "pr-1",
    number: 1,
    repository: "LUDIARS/Revisor",
    status: "open",
    checkStatus: "running",
    title: "recover stalled review",
  };
  const api = fakeRevisorApi({
    ...byNumber(pullRequest),
    "POST /v1/local-prs/pr-1/force-retry": () => ({ pullRequest: { ...pullRequest, checkStatus: "queued" } }),
    "POST /v1/local-prs/pr-1/retry": () => ({ pullRequest: { ...pullRequest, checkStatus: "queued" } }),
  });
  assert.equal(await runLocalPrCommand(["pr", "retry", "1", "--force", "--json"], {
    stdout: quiet,
    createApi: () => api,
  }), 0);
  assert.equal(await runLocalPrCommand(["pr", "retry", "1", "--fast-lane", "--json"], {
    stdout: quiet,
    createApi: () => api,
  }), 0);
  const posts = api.calls.filter((call) => call.method === "POST");
  // 打ち切りは CLI 専用の経路、 一般の retry は force を送らない。
  assert.deepEqual(posts.map(({ path, body }) => ({ path, body })), [
    { path: "/v1/local-prs/pr-1/force-retry", body: {} },
    { path: "/v1/local-prs/pr-1/retry", body: { fast_lane: true } },
  ]);
});

test("forwards --defer-push only through the CLI merge command", async () => {
  const pullRequest = {
    id: "pr-8",
    number: 8,
    repository: "LUDIARS/Revisor",
    status: "open",
    checkStatus: "test_ok",
    title: "deferred publish",
  };
  const api = fakeRevisorApi({
    ...byNumber(pullRequest),
    "POST /v1/local-prs/pr-8/merge": () => ({
      pullRequest: { ...pullRequest, publication: "deferred", mergeCommitSha: "a".repeat(40) },
    }),
  });
  const code = await runLocalPrCommand(["pr", "merge", "8", "--defer-push", "--json"], {
    stdout: quiet,
    createApi: () => api,
  });
  assert.equal(code, 0);
  const merge = api.calls.find((call) => call.method === "POST");
  assert.equal(merge.path, "/v1/local-prs/pr-8/merge");
  assert.deepEqual(merge.body, { defer_push: true });
  // マージはサーバの中で git と GitHub を待つので、長い期限で呼ぶ。
  assert.equal(merge.options.timeoutMs, LONG_API_TIMEOUT_MS);
});

test("sends a bypass merge to the CLI-only route with its reason", async () => {
  const pullRequest = {
    id: "pr-9",
    number: 9,
    repository: "LUDIARS/Revisor",
    status: "open",
    checkStatus: "queued",
    title: "recover",
  };
  const writes = [];
  const api = fakeRevisorApi({
    ...byNumber(pullRequest),
    "POST /v1/local-prs/pr-9/bypass-merge": (body) => ({
      pullRequest: { ...pullRequest, status: "merged", mergeCommitSha: "b".repeat(40), bypassMerge: body },
    }),
  });
  await runLocalPrCommand(["pr", "merge", "9", "--bypass", "--reason", "審査基盤の停止"], {
    stdout: { write(value) { writes.push(value); } },
    createApi: () => api,
  });
  const merge = api.calls.find((call) => call.method === "POST");
  assert.equal(merge.path, "/v1/local-prs/pr-9/bypass-merge");
  assert.deepEqual(merge.body, { reason: "審査基盤の停止" });
  assert.match(writes.join(""), /^Bypass-merged #9/);
});

test("marks a bypass merge as reviewed through the server", async () => {
  const pullRequest = {
    id: "pr-4",
    number: 4,
    repository: "LUDIARS/Revisor",
    status: "merged",
    checkStatus: "test_ok",
    title: "bypassed",
    bypassMerge: { reason: "outage", at: "2026-12-01T00:00:00.000Z" },
  };
  const api = fakeRevisorApi({
    ...byNumber(pullRequest),
    "POST /v1/local-prs/pr-4/bypass-reviewed": () => ({ pullRequest }),
  });
  await runLocalPrCommand(["pr", "bypass-reviewed", "4", "--note", "確認済み"], {
    stdout: quiet,
    createApi: () => api,
  });
  assert.deepEqual(api.calls.at(-1).body, { note: "確認済み" });
});

test("promotes a queued PR through the explicit fast-lane command", async () => {
  const writes = [];
  const pullRequest = {
    id: "pr-7",
    number: 7,
    repository: "LUDIARS/Revisor",
    status: "open",
    checkStatus: "queued",
    title: "ファストレーン対応",
  };
  const api = fakeRevisorApi({
    ...byNumber(pullRequest),
    "POST /v1/local-prs/pr-7/fast-lane": () => ({ pullRequest: { ...pullRequest, reviewLane: "fast" } }),
  });
  const code = await runLocalPrCommand(
    ["pr", "fast-lane", "7", "--session-id", "lictor-owner", "--json"],
    { stdout: { write(value) { writes.push(value); } }, createApi: () => api },
  );
  assert.equal(code, 0);
  assert.deepEqual(api.calls.at(-1).body, { session_id: "lictor-owner" });
  assert.equal(JSON.parse(writes.join("")).reviewLane, "fast");
});

test("rejects an oversized promotion session before calling the service", async () => {
  const api = fakeRevisorApi(byNumber({ id: "pr-7", number: 7 }));
  await assert.rejects(
    () => runLocalPrCommand(
      ["pr", "fast-lane", "7", "--session-id", "x".repeat(129)],
      { stdout: quiet, createApi: () => api },
    ),
    /session_id is invalid/,
  );
  assert.equal(api.calls.some((call) => call.method === "POST"), false);
});

test("validates a submission before sending it and posts the same body the HTTP API accepts", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-cli-submit-"));
  try {
    const bodyFile = join(directory, "body.md");
    writeFileSync(bodyFile, "## 実装内容\n- 境界を作る。\n\n## 受け入れ条件\n- テストが通る。\n", "utf8");
    const api = fakeRevisorApi({
      "POST /v1/local-prs": (body) => ({
        pullRequest: { id: "pr-1", number: 1, repository: body.repository, status: "open", checkStatus: "queued", title: body.title },
      }),
    });
    const writes = [];
    await runLocalPrCommand([
      "pr", "submit", "--repository", "LUDIARS/Revisor", "--head-ref", "feat/x",
      "--title", "DB の境界を作る", "--body-file", bodyFile,
    ], { stdout: { write(value) { writes.push(value); } }, createApi: () => api });
    assert.equal(api.calls[0].path, "/v1/local-prs");
    assert.equal(api.calls[0].body.head_ref, "feat/x");
    assert.match(writes.join(""), /^Submitted #1/);

    const rejecting = fakeRevisorApi();
    await assert.rejects(runLocalPrCommand([
      "pr", "submit", "--repository", "LUDIARS/Revisor", "--head-ref", "feat/x", "--title", "x",
    ], { stdout: quiet, createApi: () => rejecting }));
    assert.deepEqual(rejecting.calls, []);
  } finally {
    removeFixture(directory);
  }
});

test("reports an unknown PR number in the CLI's words", async () => {
  await assert.rejects(
    runLocalPrCommand(["pr", "show", "42"], {
      stdout: quiet,
      createApi: () => fakeRevisorApi({
        "GET /v1/local-prs/number/42": () => { throw notFound(); },
      }),
    }),
    /Local PR #42 was not found/,
  );
});

test("reads the queue state, runs the sweep and the pending publication on the server", async () => {
  const api = fakeRevisorApi({
    "GET /v1/review-work": () => ({ reviewQueue: { queued: 1, running: 2, lanes: { standard: 2, fast: 1 }, jobs: [{}, {}, {}] } }),
    "POST /v1/sweep": () => ({ summary: { attempted: 1, merged: 1, failed: 0 } }),
    "POST /v1/publish-pending": () => ({ summary: { pending: 0, published: 0, skipped: 0, failed: 0, entries: [] } }),
  });
  const writes = [];
  const stdout = { write(value) { writes.push(value); } };
  await runLocalPrCommand(["queue", "status"], { stdout, createApi: () => api });
  await runLocalPrCommand(["sweep"], { stdout, createApi: () => api });
  await runLocalPrCommand(["publish-pending", "--repository", "LUDIARS/Revisor"], { stdout, createApi: () => api });
  assert.match(writes[0], /queued=1 running=2 standard=2 fast=1 jobs=3/);
  assert.match(writes[1], /attempted=1 merged=1 failed=0/);
  assert.deepEqual(api.calls.at(-1).body, { repository: "LUDIARS/Revisor" });
  assert.equal(api.calls.at(-1).options.timeoutMs, LONG_API_TIMEOUT_MS);
});

test("ignores commands that are not local PR operations without contacting the server", async () => {
  let created = false;
  assert.equal(await runLocalPrCommand(["config", "path"], {
    createApi: () => {
      created = true;
      return fakeRevisorApi();
    },
  }), null);
  assert.equal(created, false);
});
