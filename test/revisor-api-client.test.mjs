import assert from "node:assert/strict";
import { createServer } from "node:http";
import test from "node:test";
import {
  RevisorApiError,
  RevisorServerUnavailableError,
  createRevisorApiClient,
  resolveRevisorApiUrl,
} from "../src/revisor-api-client.mjs";

async function serve(t, handler) {
  const requests = [];
  const server = createServer(async (request, response) => {
    const chunks = [];
    for await (const chunk of request) chunks.push(chunk);
    const body = Buffer.concat(chunks).toString("utf8");
    requests.push({ method: request.method, url: request.url, headers: request.headers, body });
    await handler(request, response, body);
  });
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  t.after(() => new Promise((resolve) => {
    server.closeAllConnections?.();
    server.close(resolve);
  }));
  return { url: `http://127.0.0.1:${server.address().port}`, requests, port: server.address().port };
}

function json(response, status, body) {
  response.writeHead(status, { "content-type": "application/json" });
  response.end(JSON.stringify(body));
}

const authorize = () => ({ authorization: "Bearer workflow-token" });

test("reads without the workflow token and changes with it", async (t) => {
  const server = await serve(t, (request, response) => json(response, 200, { ok: request.method }));
  const api = createRevisorApiClient({ baseUrl: server.url, authorize });
  assert.deepEqual(await api.get("/v1/local-prs", { query: { view: "full", include: ["a", "b"] } }), { ok: "GET" });
  assert.deepEqual(await api.post("/v1/sweep", { x: 1 }), { ok: "POST" });
  assert.deepEqual(await api.patch("/v1/repositories/LUDIARS%2FRevisor/workflow", { workflow: "github" }), { ok: "PATCH" });
  const [read, write, patch] = server.requests;
  assert.equal(read.url, "/v1/local-prs?view=full&include=a&include=b");
  assert.equal(read.headers.authorization, undefined);
  assert.equal(write.headers.authorization, "Bearer workflow-token");
  assert.equal(write.headers["content-type"], "application/json");
  assert.deepEqual(JSON.parse(write.body), { x: 1 });
  assert.equal(patch.headers.authorization, "Bearer workflow-token");
  assert.equal(patch.url, "/v1/repositories/LUDIARS%2FRevisor/workflow");
});

test("turns an error answer into an error with its status and message", async (t) => {
  const server = await serve(t, (request, response) => request.url.startsWith("/missing")
    ? json(response, 404, { error: "Local PR not found." })
    : json(response, 409, { error: { code: "conflict", message: "head moved" } }));
  const api = createRevisorApiClient({ baseUrl: server.url, authorize });
  await assert.rejects(api.get("/missing"), (error) =>
    error instanceof RevisorApiError && error.status === 404 && error.message === "Local PR not found.");
  await assert.rejects(api.post("/conflict"), (error) =>
    error instanceof RevisorApiError && error.status === 409 && error.message === "head moved");
});

test("says the server is down instead of falling back to the database", async () => {
  const closed = createServer();
  await new Promise((resolve) => closed.listen(0, "127.0.0.1", resolve));
  const port = closed.address().port;
  await new Promise((resolve) => closed.close(resolve));
  const api = createRevisorApiClient({ baseUrl: `http://127.0.0.1:${port}`, authorize });
  await assert.rejects(api.get("/v1/repositories"), RevisorServerUnavailableError);
});

test("gives up after its deadline", async (t) => {
  const server = await serve(t, () => {
    // 答えない。
  });
  const api = createRevisorApiClient({ baseUrl: server.url, authorize });
  await assert.rejects(api.get("/slow", { timeoutMs: 50 }), /did not answer within/);
});

test("talks only to plain loopback HTTP and does not send a token to a missing one", async () => {
  const api = createRevisorApiClient({ baseUrl: "http://example.invalid:4240", authorize });
  await assert.rejects(async () => api.get("/v1/repositories"), /only talks to plain loopback HTTP/);
  const missing = createRevisorApiClient({
    baseUrl: "http://127.0.0.1:1",
    authorize: () => { throw new Error("workflow token is not configured"); },
  });
  await assert.rejects(async () => missing.post("/v1/sweep"), /workflow token is not configured/);
});

test("finds the server from the Excubitor-injected port before the catalog", () => {
  assert.equal(resolveRevisorApiUrl({ REVISOR_PORT: "4999" }), "http://127.0.0.1:4999");
});

test("sends the token with a read that asks for it", async (t) => {
  const server = await serve(t, (request, response) => json(response, 200, {}));
  const api = createRevisorApiClient({ baseUrl: server.url, authorize });
  await api.get("/v1/push-handoffs/x", { authenticated: true });
  assert.equal(server.requests[0].headers.authorization, "Bearer workflow-token");
});
