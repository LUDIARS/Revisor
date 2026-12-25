#!/usr/bin/env node
// `revisor-native serve` next to a stand-in for Concordia: the outcomes of the reviews and merges made while it
// is away arrive once when it is back, also over a restart of Revisor; without a key none are kept. And Augur's
// accepted run is taken on the workflow token.
//
//   node native/tests/serve/concordia-notices.mjs --bin <build>/revisor-native
import { execFileSync } from "node:child_process";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { createServer } from "node:http";
import { randomBytes } from "node:crypto";
import { dirname, join } from "node:path";
import { bin, checkout, cleanUp, expect, finish, freePort, root, serve, waitFor } from "./harness.mjs";

// A made-up key for the temporary config only.
const NOTICE_KEY = `notice-${randomBytes(9).toString("base64url")}`;
const cli = join(dirname(bin), process.platform === "win32" ? "revisor.exe" : "revisor");
const free = checkout("Free");

const port = await freePort();
mkdirSync(join(root, "Excubitor", "catalog"), { recursive: true });
writeFileSync(join(root, "Excubitor", "catalog", "services.yaml"), `services:\n  - code: concordia\n    port: ${port}\n`);

/** Concordia's POST /v1/revisor/notices, as far as Revisor sees it. */
async function concordia() {
  const received = [];
  const server = createServer((request, response) => {
    let text = "";
    request.on("data", (chunk) => { text += chunk; });
    request.on("end", () => {
      const right = request.headers["x-hub-token"] === NOTICE_KEY;
      if (request.url === "/v1/revisor/notices" && right) received.push(JSON.parse(text));
      response.writeHead(request.url !== "/v1/revisor/notices" ? 404 : right ? 202 : 401, { "content-type": "application/json" });
      response.end("{}");
    });
  });
  await new Promise((ready) => { server.listen(port, "127.0.0.1", ready); });
  return { received, close: () => new Promise((done) => { server.close(done); server.closeAllConnections(); }) };
}

const seedReady = async (store) => {
  const created = await store.createPullRequest({ repository: "Example/Free", title: "審査済み", body: "本文", author: "author",
    headRef: "feat/ready", baseRef: "main", baseSha: free.base, headSha: free.ready });
  return store.updatePullRequest(created.id, { checkStatus: "test_ok", reviewedHeadSha: free.ready });
};
const withKey = (environment) => {
  execFileSync(cli, ["config", "concordia-notice-token", "set", "--stdin"], { input: `${NOTICE_KEY}\n`, env: { ...process.env, ...environment } });
  const status = execFileSync(cli, ["config", "concordia-notice-token", "status"], { encoding: "utf8", env: { ...process.env, ...environment } });
  expect("the key is stored", status === "configured\n", status);
};
/** No scanner is installed where this runs. */
const withoutScan = (environment) => {
  const config = JSON.parse(readFileSync(environment.REVISOR_CONFIG_PATH, "utf8"));
  config.settings = { ...config.settings, securityScanEnabled: false };
  writeFileSync(environment.REVISOR_CONFIG_PATH, JSON.stringify(config));
};
const pause = (ms) => new Promise((next) => setTimeout(next, ms));
const headline = (notice) => notice.text.split("\n")[0];

try {
  // No key: the merge goes as before and nothing is kept for later.
  const silent = await serve("silent", { "Example/Free": free }, seedReady);
  const verification = (headSha) => ({ source: "augur", headSha, runId: "run-1", decision: "accept", by: "tester",
    at: "2026-12-25T00:00:00.000Z", summary: { total: 1, passed: 1, failed: 0, skipped: 0, error: 0 },
    bundle: { kind: "suite", testIds: ["unit"] }, reportUrl: null, note: "" });
  const path = `/v1/local-prs/${silent.seeded.id}/verification`;
  const accepted = await silent.send("POST", path, verification(free.ready));
  expect("Augur's accepted run is recorded", accepted.status === 200
    && accepted.value.pullRequest?.externalVerification?.runId === "run-1"
    && accepted.value.pullRequest?.decision?.externalVerification?.current === true, accepted);
  const older = await silent.send("POST", path, verification(free.base));
  expect("a run on another head is a 409", older.status === 409 && older.value.headSha === free.ready, older);
  const rejected = await silent.send("POST", path, { ...verification(free.ready), decision: "reject" });
  expect("a rejected run is a 400", rejected.status === 400, rejected);
  const unknown = await silent.send("POST", "/v1/local-prs/none/verification", verification(free.ready));
  expect("an unknown PR is a 404 with its code", unknown.status === 404 && unknown.value.error?.code === "not_found", unknown);
  const bare = await silent.send("POST", path, verification(free.ready), { authorization: "Bearer wrong" });
  expect("without the workflow token it is a 401", bare.status === 401, bare);
  await silent.stop();

  const away = await serve("away", { "Example/Free": free }, seedReady, (environment) => { withoutScan(environment); withKey(environment); });
  const merged = await away.send("POST", `/v1/local-prs/${away.seeded.id}/merge`, { defer_push: true });
  expect("the merge does not wait for Concordia", merged.status === 200 && merged.value.pullRequest?.status === "merged", merged);
  const clash = await away.submit("feat/clash");
  const id = clash.value.pullRequest?.id;
  const returned = await waitFor(async () => {
    const { value } = await away.send("GET", `/v1/local-prs/${id}`);
    return value.pullRequest?.checkStatus === "action_required" ? value.pullRequest : null;
  }, 30_000);
  expect("the worker gives the conflicting PR back", Boolean(returned), clash);
  await pause(1500);
  await away.stop();

  const hub = await concordia();
  const back = await serve("away", {});
  await waitFor(() => hub.received.length >= 2, 70_000);
  await pause(3000);
  const lines = hub.received.map(headline);
  expect("both outcomes arrive once, in order", lines.length === 2
    && lines[0] === `✅ Revisor レビュー完了: Example/Free#${away.seeded.number} は Test OK で自動マージされました。`
    && lines[1] === `🔴 Revisor レビュー完了: Example/Free#${returned?.number} はマージできません。`, lines);
  const subjects = hub.received.map(({ event, repository, prNumber }) => `${event} ${repository} ${prNumber}`);
  expect("they name the kind, the repository and the number", subjects.join() === `merged Example/Free ${away.seeded.number},action_required Example/Free ${returned?.number}`, subjects);
  expect("they carry when it happened", hub.received.every((notice) => Number.isInteger(notice.ts) && notice.ts < Date.now()), hub.received);
  await back.stop();
  const again = await serve("away", {});
  await pause(3000);
  expect("a restart sends nothing again", hub.received.length === 2, hub.received.map(headline));
  await again.stop();
  await hub.close();
} finally {
  cleanUp();
}
finish("concordia notices");
