#!/usr/bin/env node
// `revisor-native serve` without the link between services: a program of this machine reads the pull requests, waits for
// a change without a key, and can neither write there nor get in from outside.
//
//   node native/tests/serve/state-read.mjs --bin <build>/revisor-native
import { readFileSync, writeFileSync } from "node:fs";
import { request } from "node:http";
import { connect } from "node:net";
import { networkInterfaces } from "node:os";
import { join } from "node:path";
import { checkout, cleanUp, expect, finish, load, serve } from "./harness.mjs";

const { LocalPrStore } = await load("src/state-store.mjs");
const { resolveDbTarget } = await load("src/db-target.mjs");
const WAIT = "/v1/state/wait";
const LIST = "/v1/state/local-prs";
const free = checkout("Free");
const seed = async (store) => {
  const { id } = await store.createPullRequest({ repository: "Example/Free", title: "一つ目", body: "本文", author: "author",
    headRef: "feat/ready", baseRef: "main", baseSha: free.base, headSha: free.ready });
  // Reviewed, so that no worker takes it.
  return store.updatePullRequest(id, { checkStatus: "test_ok", reviewedHeadSha: free.ready });
};

try {
  const server = await serve("open", { "Example/Free": free }, seed);
  /** Without a key, unless `headers` brings one. */
  const ask = (path, { method = "GET", headers = {} } = {}) => new Promise((done, reject) => {
    request({ host: "127.0.0.1", port: server.port, path, method, headers }, (response) => {
      let body = "";
      response.setEncoding("utf8").on("data", (chunk) => { body += chunk; }).on("end", () => done({ status: response.statusCode, value: JSON.parse(body) }));
    }).on("error", reject).end();
  });
  const after = ({ value }) => `${WAIT}?epoch=${value.epoch}&position=${value.position}`;
  const { id } = server.seeded;
  expect("the link between services is shut", !server.output().includes("service link"), server.output());

  const first = await ask(WAIT);
  expect("the first wait says to read everything", first.status === 200 && first.value.resync === true && first.value.position >= 1, first);
  const listed = await ask(`${LIST}?state=open`);
  const [item] = listed.value.items ?? [];
  expect("the list has the record and the versions", listed.value.items?.length === 1 && item.id === id && item.reviewBasis === null
    && /^[0-9a-f]{16}$/.test(item.basisInForce?.reviewPolicyVersion), listed);

  // Another process, as the review worker is.
  const other = new LocalPrStore({ path: join(server.directory, "revisor.db"), database: resolveDbTarget({}), legacyPath: join(server.directory, "revisor.state.json") });
  const waiting = ask(after(first));
  const wrote = performance.now();
  await other.updatePullRequest(id, { advisories: ["別の処理の印"] });
  await other.close();
  const changed = await waiting;
  expect("a write of another process ends the wait", changed.value.position > first.value.position && changed.value.resync === false && performance.now() - wrote < 3000, changed);
  expect("and what was written is read", (await ask(`${LIST}?updatedAfter=${encodeURIComponent(item.updatedAt)}`)).value.items?.[0]?.advisories?.[0] === "別の処理の印");
  const configPath = join(server.directory, "config.json");
  const config = JSON.parse(readFileSync(configPath, "utf8"));
  writeFileSync(configPath, JSON.stringify({ ...config, settings: { ...config.settings, autoMergeRiskThreshold: 7 } }));
  const ruled = await ask(after(changed));
  expect("another threshold says to read everything", ruled.value.resync === true
    && (await ask(LIST)).value.items[0].basisInForce.decisionPolicyVersion !== item.basisInForce.decisionPolicyVersion, ruled);

  const before = JSON.stringify((await ask(LIST)).value);
  const token = (await server.send("GET", "/v1/repositories")).status === 200;
  for (const method of ["POST", "PUT", "PATCH", "DELETE"]) {
    for (const path of [WAIT, LIST]) {
      expect(`${method} ${path} is refused without a key`, (await ask(path, { method })).status === 401);
      expect(`${method} ${path} is not there with one`, token && (await server.send(method, path)).status === 404);
    }
    // Below the list there is nothing: the pages answer, which take no such request.
    const below = await Promise.all([ask(`${LIST}/${id}/merge`, { method }), server.send(method, `${LIST}/${id}/merge`)]);
    expect(`${method} below the list is refused`, below.every(({ status }) => status >= 400 && status < 500), below);
  }
  expect("nothing was written", JSON.stringify((await ask(LIST)).value) === before);
  expect("the writes beside it still ask for the key", (await ask(`/v1/local-prs/${id}/merge`, { method: "POST" })).status === 401);

  for (const headers of [{ host: "revisor.example.com" }, { origin: "https://example.com" }, { "sec-fetch-site": "cross-site" }]) {
    const answers = await Promise.all([ask(WAIT, { headers }), ask(LIST, { headers })]);
    expect(`${Object.keys(headers)[0]} of somewhere else is refused`, answers.every(({ status, value }) => status === 401 && value.items === undefined && value.epoch === undefined), answers);
  }
  const outside = Object.values(networkInterfaces()).flat().find(({ family, internal }) => family === "IPv4" && !internal)?.address;
  if (outside) {
    const reached = await new Promise((done) => {
      const socket = connect({ host: outside, port: server.port }, () => { socket.destroy(); done(true); });
      socket.on("error", () => done(false));
    });
    expect("the port is shut on the address that other machines see", !reached);
  } else console.log("skip the address that other machines see: this machine has none");

  const held = ask(after(ruled)).then(() => null, () => null);
  await new Promise((next) => setTimeout(next, 200));
  const stopping = performance.now();
  await server.stop();
  await held;
  expect("it stops at once while one waits", performance.now() - stopping < 5000);
} finally {
  cleanUp();
}
finish("state read");
