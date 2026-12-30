import assert from "node:assert/strict";
import { webcrypto } from "node:crypto";
import test from "node:test";
import { createClientRequest } from "../src/ui-client-request.mjs";
import { createReviewChains, newChainId, reviewProgressRows } from "../src/ui-pr-chains.mjs";

const envelope = (chain, seq, chainState, trace, extra = {}) => ({ chain, call: "1", seq, chainState, trace, ...extra });
const row = (unit, name, status, extra = {}) => ({ unit, name, status, seq: 1, ...extra });

/** A page with a scripted server: `answers` are given to the requests in turn; an Error is thrown. */
function page({ connected = true, answers = [] } = {}) {
  const requests = [];
  const sent = [];
  const changes = [];
  const waiting = [];
  const state = { connected, clock: 10_000 };
  const chains = createReviewChains({
    request: async (path, options) => {
      requests.push([path, options?.body ? JSON.parse(options.body) : null]);
      const answer = answers.shift();
      if (answer instanceof Error) throw answer;
      return typeof answer === "function" ? answer(requests.at(-1)) : answer;
    },
    send: (message) => { if (state.connected) sent.push(message); return state.connected; },
    onChange: (prId, ended) => changes.push([prId, ended]),
    newId: () => "c1",
    schedule: (run) => waiting.push(run),
    now: () => state.clock,
  });
  return { chains, requests, sent, changes, waiting, state, answers };
}

test("a review is started with a context and followed over the WebSocket to its end", async () => {
  const { chains, requests, sent, changes } = page({ answers: [envelope("c1", 3, "pending", [row("1.1", "queue", "running")])] });
  await chains.start("lpr/1");
  assert.deepEqual(requests, [["/api/local-prs/lpr%2F1/retry", { ctx: { chain: "c1", call: "1", unitLimit: 256 } }]]);
  assert.deepEqual(sent, [{ type: "chain.read", requestId: 1, chain: "c1", call: "1", afterSeq: 3 }]);
  chains.message({ type: "chain.response", requestId: 1, envelope: envelope("c1", 3, "pending", []) });
  chains.message({ type: "chain.push", requestId: 1, envelope: envelope("c1", 5, "pending", [row("1.1", "queue", "succeeded"), row("1.2", "workspace", "running")]) });
  assert.deepEqual([...chains.get("lpr/1").units.values()].map((unit) => [unit.name, unit.status]), [["queue", "succeeded"], ["workspace", "running"]]);
  chains.message({ type: "chain.push", requestId: 9, envelope: envelope("c1", 6, "failed", []) }); // nobody's
  assert.equal(chains.get("lpr/1").state, "pending");
  chains.message({ type: "chain.push", requestId: 1, envelope: envelope("c1", 9, "succeeded", []) });
  assert.equal(chains.get("lpr/1").state, "succeeded");
  assert.deepEqual(changes.at(-1), ["lpr/1", true]);
});

test("a lost answer is asked for once more with the same chain; a refusal is not", async () => {
  const lost = page({ answers: [new TypeError("fetch failed"), envelope("c1", 1, "succeeded", [])] });
  await lost.chains.start("a");
  assert.equal(lost.requests.length, 2);
  assert.deepEqual(lost.requests[0], lost.requests[1]);
  assert.equal(lost.sent.length, 0);

  const refusal = Object.assign(new Error("審査中"), { refused: true });
  const refused = page({ answers: [refusal] });
  await assert.rejects(refused.chains.start("a"), refusal);
  assert.equal(refused.requests.length, 1);
});

test("a server without chains (Node) starts the review as before", async () => {
  const { chains, sent } = page({ answers: [{ pullRequest: { id: "a" } }] });
  await chains.start("a");
  assert.equal(chains.get("a"), null);
  assert.equal(sent.length, 0);
});

test("without a WebSocket the chain is read by GET until the socket is back", async () => {
  const { chains, requests, sent, waiting, state, answers } = page({ connected: false });
  chains.follow("a", "c7");
  assert.equal(waiting.length, 1);
  answers.push(envelope("c7", 4, "pending", [row("1.1", "queue", "running")]));
  await waiting.shift()();
  assert.equal(requests[0][0], "/api/chains/c7/1?afterSeq=0");
  assert.equal(waiting.length, 1);
  state.connected = true;
  chains.connected();
  assert.deepEqual(sent.map((message) => message.afterSeq), [4]);
  await waiting.shift()(); // the timer that was still running reads nothing more
  assert.equal(requests.length, 1);
  chains.disconnected();
  assert.equal(waiting.length, 1);
});

test("a page whose pushes went to another page reads again when the PR changes", async () => {
  const { chains, requests, state, answers } = page();
  chains.follow("a", "c7");
  chains.message({ type: "chain.response", requestId: 1, envelope: envelope("c7", 2, "pending", []) });
  await chains.changed("a");
  assert.equal(requests.length, 0);
  state.clock += 5000;
  answers.push(envelope("c7", 8, "succeeded", []));
  await chains.changed("a");
  assert.equal(requests[0][0], "/api/chains/c7/1?afterSeq=2");
  assert.equal(chains.get("a").state, "succeeded");
  await chains.changed("b");
  assert.equal(requests.length, 1);
});

test("a chain the server no longer has is forgotten, and a newer one takes its place", () => {
  const { chains } = page();
  chains.follow("a", "c1");
  chains.message({ type: "chain.error", requestId: 1, code: "CHAIN_NOT_FOUND", retryable: false });
  assert.equal(chains.get("a"), null);
  chains.follow("a", "c2");
  chains.follow("a", "c3");
  chains.message({ type: "chain.push", requestId: 2, envelope: envelope("c2", 9, "succeeded", []) });
  assert.equal(chains.get("a").chain, "c3");
  assert.equal(chains.get("a").state, "pending");
});

test("the units are shown as a tree with names, results and times", () => {
  const units = new Map([
    row("1", "local-pr-review", "running"),
    row("1.3", "checks", "running"),
    row("1.3.10", "reviewer", "accepted"),
    row("1.3.2", "tests", "running"),
    row("1.3.2.2", "bundle", "succeeded", { key: "test-1", result: { status: "failed", total: 3, passed: 2, failed: 1, skipped: 0 },
      startedAt: "2026-01-01T00:00:00.000Z", finishedAt: "2026-01-01T00:01:05.000Z" }),
    row("1.3.2.1", "setup", "succeeded", { result: { total: 1, passed: 1, failed: 0, skipped: 0,
      bundles: [{ key: "test-1", count: 3, names: ["結合テスト", "b", "c"] }] } }),
    row("1.1", "queue", "succeeded", { result: { lane: "standard", ahead: 2 } }),
    row("1.4", "verdict", "failed", { error: { kind: "superseded" } }),
    row("1.5", "narrative", "succeeded"),
  ].map((unit) => [unit.unit, unit]));
  const rows = reviewProgressRows({ units });
  assert.deepEqual(rows.map((entry) => [entry.depth, entry.label]), [
    [0, "順番待ち"], [0, "変更の説明文"], [0, "検査"], [1, "登録テスト"], [2, "テスト前の検査と準備"], [2, "テスト 結合テスト ほか 2 件"], [1, "LLM のレビュー"], [0, "判定"],
  ]);
  const bundle = rows[5];
  assert.deepEqual([bundle.state, bundle.tone, bundle.detail, bundle.seconds], ["完了", "bad", "2 / 3 件合格", 65]);
  assert.equal(rows[0].detail, "");
  assert.deepEqual([rows[7].detail, rows[7].tone], ["新しい審査に置き換わりました", "bad"]);
});

test("a chain id is a UUID v4, also on a page without crypto.randomUUID", () => {
  const ids = new Set(Array.from({ length: 50 }, () => newChainId(webcrypto)));
  assert.equal(ids.size, 50);
  for (const id of ids) assert.match(id, /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/);
});

test("a refusal of a chain is told in its own words", async () => {
  const answer = (error) => createClientRequest("token", async () => ({ ok: false, json: async () => ({ error }) }))("/x");
  await assert.rejects(answer({ code: "CHAIN_BUSY", retryable: true, message: "同時に進める数の上限です" }),
    (error) => error.message === "同時に進める数の上限です" && error.code === "CHAIN_BUSY" && error.refused);
  await assert.rejects(answer("審査中です"), (error) => error.message === "審査中です" && error.refused);
  await assert.rejects(answer(undefined), /Request failed/);
});
