import assert from "node:assert/strict";
import test from "node:test";
import {
  loadConcordiaContext,
  notifyConcordiaChat,
  readConcordiaProjectOrigin,
} from "../src/concordia-context.mjs";

test("publishes lifecycle status to Concordia chat for Discord egress", async () => {
  let request;
  const sent = await notifyConcordiaChat({
    baseUrl: "http://127.0.0.1:11111/",
    sessionId: "lictor-review",
    text: "PR status",
    transport: async (url, options) => {
      request = { url, options };
      return { ok: true };
    },
  });
  assert.equal(sent, true);
  assert.equal(request.url, "http://127.0.0.1:11111/v1/chat");
  assert.deepEqual(JSON.parse(request.options.body), {
    channel: "報告",
    session_id: "lictor-review",
    author_label: "Revisor",
    text: "PR status",
  });
});

test("does not claim Discord delivery without a Concordia session binding", async () => {
  let called = false;
  const sent = await notifyConcordiaChat({
    baseUrl: "http://127.0.0.1:11111/",
    sessionId: null,
    text: "PR status",
    transport: async () => {
      called = true;
      return { ok: true };
    },
  });
  assert.equal(sent, false);
  assert.equal(called, false);
});

test("reads live Concordia context", async () => {
  const context = await loadConcordiaContext({
    baseUrl: "http://127.0.0.1:11111",
    repository: "LUDIARS/Revisor",
    headRef: "feat/review",
    transport: async () => ({
      ok: true,
      json: async () => ({
        sessions: [{
          session: {
            id: "session-http",
            provider: "claude",
            repo_origin: "LUDIARS/Revisor",
            branch: "feat/review",
          },
          conversation: [{ payload: { text: "review request" } }],
        }],
      }),
    }),
  });
  assert.equal(context.source, "concordia-http");
  assert.equal(context.provider, "claude");
  assert.match(context.text, /review request/);
});

test("live context is absent, not an error, when Concordia is stopped or answers badly", async () => {
  const request = { baseUrl: "http://127.0.0.1:11111", repository: "LUDIARS/Revisor", headRef: "feat/review" };
  assert.equal(await loadConcordiaContext({
    ...request,
    transport: async () => { throw new TypeError("fetch failed"); },
  }), null);
  assert.equal(await loadConcordiaContext({ ...request, transport: async () => ({ ok: false, status: 503 }) }), null);
  assert.equal(await loadConcordiaContext({ ...request, baseUrl: null, transport: async () => assert.fail("no URL, no call") }), null);
});

test("reads a project code's registered origin over Concordia's HTTP API", async () => {
  let url;
  const origin = await readConcordiaProjectOrigin({
    baseUrl: "http://127.0.0.1:11111/",
    code: "Lo",
    transport: async (value) => {
      url = value;
      return { ok: true, status: 200, json: async () => ({ code: "Lo", repo_origin: "https://github.com/LUDIARS/Lorica" }) };
    },
  });
  assert.equal(url, "http://127.0.0.1:11111/v1/project-codes/Lo/origin");
  assert.equal(origin, "https://github.com/LUDIARS/Lorica");
});

test("an unknown project code or an unset origin reads as unregistered", async () => {
  const answer = (status, body) => async () => ({ ok: status === 200, status, json: async () => body });
  const read = transport => readConcordiaProjectOrigin({ baseUrl: "http://127.0.0.1:11111", code: "Lo", transport });
  assert.equal(await read(answer(404, { error: "project_code_not_found" })), null);
  assert.equal(await read(answer(400, { error: "invalid_project_code" })), null);
  assert.equal(await read(answer(200, { code: "Lo", repo_origin: null })), null);
});

test("a stopped or misbehaving Concordia makes the origin unverifiable instead of unregistered", async () => {
  const read = (transport, baseUrl = "http://127.0.0.1:11111") =>
    readConcordiaProjectOrigin({ baseUrl, code: "Lo", transport });
  await assert.rejects(read(async () => { throw new TypeError("fetch failed"); }), /fetch failed/);
  await assert.rejects(read(async () => ({ ok: false, status: 500 })), /concordia-status-500/);
  await assert.rejects(read(async () => ({ ok: true, status: 200, json: async () => ({ code: "Other", repo_origin: "x" }) })),
    /concordia-invalid-response/);
  await assert.rejects(read(async () => ({ ok: true, status: 200, json: async () => ({ code: "Lo", repo_origin: 1 }) })),
    /concordia-invalid-response/);
  await assert.rejects(read(async () => assert.fail("no URL, no call"), null), /concordia-unavailable/);
});
