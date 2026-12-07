import assert from "node:assert/strict";
import test from "node:test";
import {
  decisionSettingsKey,
  filterByState,
  ListResponseCache,
  listResponseBody,
  parseListIncludes,
  PrListCache,
  renderListResponse,
  summaryProjection,
} from "../src/pr-list-cache.mjs";

test("caches a built list by version and decision settings", async () => {
  const cache = new PrListCache();
  let builds = 0;
  const build = () => ({ builds: ++builds });
  const first = await cache.read({ version: "1:0", settingsKey: "settings-a", build });
  assert.strictEqual(await cache.read({ version: "1:0", settingsKey: "settings-a", build }), first);
  assert.equal(builds, 1);
  assert.notStrictEqual(await cache.read({ version: "2:0", settingsKey: "settings-a", build }), first);
  assert.notStrictEqual(await cache.read({ version: "2:0", settingsKey: "settings-b", build }), first);
  assert.equal(builds, 3);
});

test("does not cache lists without a version", async () => {
  const cache = new PrListCache();
  let builds = 0;
  const build = () => ({ builds: ++builds });
  const unversioned = await cache.read({ version: null, settingsKey: "settings", build });
  assert.notStrictEqual(await cache.read({ version: null, settingsKey: "settings", build }), unversioned);
  assert.notStrictEqual(await cache.read({ version: "1:0", settingsKey: "settings", build }), unversioned);
  assert.equal(builds, 3);
});

test("keys only settings that affect pull request decisions", () => {
  const settings = {
    autoMergeEnabled: true,
    autoMergeRiskThreshold: "medium",
    autoMergeRequiresRuntimeVerificationClear: true,
    workerCount: 1,
  };
  const key = decisionSettingsKey(settings);
  assert.equal(key, decisionSettingsKey({ ...settings, workerCount: 2 }));
  assert.notEqual(key, decisionSettingsKey({ ...settings, autoMergeEnabled: false }));
  assert.notEqual(key, decisionSettingsKey({ ...settings, autoMergeRiskThreshold: "high" }));
  assert.notEqual(key, decisionSettingsKey({ ...settings, autoMergeRequiresRuntimeVerificationClear: false }));
});

test("projects only the fields needed by PR cards", () => {
  const summary = summaryProjection({
    id: "pr-1", number: 1, repository: "LUDIARS/Revisor", title: "一覧を軽量化する",
    status: "open", checkStatus: "queued", createdAt: "2026-08-13T00:00:00.000Z",
    updatedAt: "2026-08-13T00:01:00.000Z", decision: { state: "needs_human" },
    headSha: "a".repeat(40), externalVerification: null,
    anatomia: {}, body: "details", ci: [], lifecycleEvents: [], reviewPlan: {}, mergeRisk: {},
  });
  assert.deepEqual(Object.keys(summary), [
    "id", "number", "repository", "title", "status", "checkStatus", "reviewLane",
    "headSha", "reviewReportVersion", "mergeCommitSha", "externalVerification", "createdAt", "updatedAt", "decision",
  ]);
  for (const field of ["anatomia", "body", "ci", "lifecycleEvents", "reviewPlan", "mergeRisk"]) {
    assert.equal(field in summary, false);
  }
});

test("filters PRs by requested state", () => {
  const pullRequests = [{ status: "open" }, { status: "merged" }, { status: "closed" }];
  assert.deepEqual(filterByState(pullRequests, "open"), [pullRequests[0]]);
  assert.deepEqual(filterByState(pullRequests, "merged"), [pullRequests[1]]);
  assert.deepEqual(filterByState(pullRequests, "closed"), [pullRequests[2]]);
  assert.strictEqual(filterByState(pullRequests, "all"), pullRequests);
});

test("serializes summary projections and preserves full all records", () => {
  const pullRequests = [{
    id: "pr-1", number: 1, repository: "LUDIARS/Revisor", title: "一覧を軽量化する",
    status: "open", checkStatus: "queued", reviewLane: "standard",
    headSha: "a".repeat(40), externalVerification: null,
    createdAt: "2026-08-13T00:00:00.000Z", updatedAt: "2026-08-13T00:01:00.000Z",
    decision: { state: "needs_human" }, body: "full",
  }];
  assert.deepEqual(JSON.parse(listResponseBody(pullRequests, { view: "summary", state: "open" })), {
    pullRequests: [{
      id: "pr-1", number: 1, repository: "LUDIARS/Revisor", title: "一覧を軽量化する",
      status: "open", checkStatus: "queued", reviewLane: "standard",
      headSha: "a".repeat(40), reviewReportVersion: null, mergeCommitSha: null, externalVerification: null,
      createdAt: "2026-08-13T00:00:00.000Z", updatedAt: "2026-08-13T00:01:00.000Z",
      decision: { state: "needs_human" },
    }],
  });
  assert.equal(
    listResponseBody(pullRequests, { view: "full", state: "all" }),
    JSON.stringify({ pullRequests: pullRequests.map((pullRequest) => ({ ...pullRequest, reviewReportVersion: null })) }),
  );
});

test("drops review report bodies from the full list but keeps their version", () => {
  const reviewReport = { version: 1, attemptId: "job-1", headSha: "a".repeat(40), entries: [{ output: "large" }] };
  const pullRequests = [
    { id: "pr-1", status: "open", body: "full", reviewReport },
    { id: "pr-2", status: "merged", body: "legacy" },
  ];
  const full = JSON.parse(listResponseBody(pullRequests, { view: "full", state: "all" })).pullRequests;
  assert.deepEqual(full, [
    { id: "pr-1", status: "open", body: "full", reviewReportVersion: 1 },
    { id: "pr-2", status: "merged", body: "legacy", reviewReportVersion: null },
  ]);
  // The cached source records stay intact for the detail route.
  assert.deepEqual(pullRequests[0].reviewReport, reviewReport);
  const open = JSON.parse(listResponseBody(pullRequests, { view: "full", state: "open" })).pullRequests;
  assert.deepEqual(open.map((pullRequest) => pullRequest.id), ["pr-1"]);
});

test("returns review report bodies in the full list only when explicitly included", () => {
  const pullRequests = [{ id: "pr-1", status: "open", reviewReport: { version: 1, entries: [] } }];
  assert.equal(
    listResponseBody(pullRequests, { view: "full", state: "all", includeReviewReport: true }),
    JSON.stringify({ pullRequests }),
  );
  // summary ignores the include flag and keeps its projection.
  const summary = JSON.parse(listResponseBody(pullRequests, { view: "summary", state: "all", includeReviewReport: true }));
  assert.equal("reviewReport" in summary.pullRequests[0], false);
  assert.equal(summary.pullRequests[0].reviewReportVersion, 1);
});

test("parses include query values", () => {
  assert.deepEqual(parseListIncludes([]), { includeReviewReport: false });
  assert.deepEqual(parseListIncludes(["reviewReport"]), { includeReviewReport: true });
  assert.deepEqual(parseListIncludes(["reviewReport,", " reviewReport "]), { includeReviewReport: true });
  assert.equal(parseListIncludes(["body"]), null);
});

test("keeps complete review reports out of summary cards", () => {
  const summary = summaryProjection({ id: "pr-1", reviewReport: { version: 1, entries: [{ output: "large" }] } });
  assert.equal(summary.reviewReportVersion, 1);
  assert.equal("reviewReport" in summary, false);
});

test("caches list response bodies by source and view-state key", async () => {
  const cache = new ListResponseCache();
  const source = [];
  let builds = 0;
  const build = () => `body-${++builds}`;
  assert.strictEqual(await cache.render(source, "full|all", build), await cache.render(source, "full|all", build));
  assert.equal(await cache.render(source, "summary|open", build), "body-2");
  assert.equal(await cache.render(source, "full|all", build), "body-1");
  assert.equal(await cache.render([], "full|all", build), "body-3");
  assert.equal(builds, 3);
});

test("a failed list response build is not cached", async () => {
  const cache = new ListResponseCache();
  const source = [];
  let builds = 0;
  const build = async () => {
    builds += 1;
    if (builds === 1) throw new Error("database busy");
    return "body";
  };
  await assert.rejects(() => cache.render(source, "full|all", build), /database busy/);
  assert.equal(await cache.render(source, "full|all", build), "body");
  assert.equal(builds, 2);
});

test("renders the review-report list after reading only the filtered reports", async () => {
  const pullRequests = [
    { id: "open-1", status: "open", reviewReportVersion: 2 },
    { id: "merged-1", status: "merged", reviewReportVersion: 1 },
  ];
  const requested = [];
  const body = await renderListResponse(pullRequests, {
    view: "full",
    state: "open",
    includeReviewReport: true,
    readReviewReports: async (ids) => {
      requested.push(...ids);
      return new Map([["open-1", { version: 2, entries: [] }]]);
    },
  });
  assert.deepEqual(requested, ["open-1"]);
  assert.deepEqual(JSON.parse(body).pullRequests, [
    { id: "open-1", status: "open", reviewReport: { version: 2, entries: [] } },
  ]);
  const summary = await renderListResponse(pullRequests, {
    view: "summary",
    state: "all",
    includeReviewReport: true,
    readReviewReports: async () => {
      throw new Error("summary cards never read report bodies");
    },
  });
  assert.equal(JSON.parse(summary).pullRequests.length, 2);
});
