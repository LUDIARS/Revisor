#!/usr/bin/env node
// `revisor-native serve` with the link between services: it opens only when it was configured, other services read
// the pull requests of the state DB through it, and a configuration that is not valid stops the start.
//
//   node native/tests/serve/service-link.mjs --bin <build>/revisor-native
import { execFileSync, spawn } from "node:child_process";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { createInterface } from "node:readline";
import { bin, checkout, cleanUp, expect, finish, load, serve } from "./harness.mjs";

const { LocalPrStore } = await load("src/state-store.mjs");
const { resolveDbTarget } = await load("src/db-target.mjs");
const program = (name) => join(dirname(bin), process.platform === "win32" ? `${name}.exe` : name);
const LIST = 0x0801;
const READ = 0x0802;
const SUBMIT = 0x0803;
const REVIEW = 0x0804;
const MERGE = 0x0805;
const VERSIONS = 0x0806;
const CHANGES = 0x0807;
const REPOSITORIES = 0x0808;
const REPORT = 0x0809;
const PROMOTE = 0x080a;
const CLOSE = 0x080b;
const VERIFY = 0x080c;
const WAIT = 0x080d;
const WORKER = "concordia_worker_test";
const free = checkout("Free");

const seed = async (store) => {
  const created = [];
  for (const title of ["一つ目", "二つ目"]) {
    const { id } = await store.createPullRequest({ repository: "Example/Free", title, body: "本文", author: "author",
      headRef: "feat/ready", baseRef: "main", baseSha: free.base, headSha: free.ready });
    // Reviewed, so that no worker takes it.
    created.push(await store.updatePullRequest(id, { checkStatus: "test_ok", reviewedHeadSha: free.ready }));
  }
  return created;
};
const configure = (value) => (environment, directory) => {
  // Where the versions of the services are looked up.
  mkdirSync(join(directory, "Excubitor", "catalog"), { recursive: true });
  // No scanner is installed where this runs.
  const config = JSON.parse(readFileSync(environment.REVISOR_CONFIG_PATH, "utf8"));
  config.settings = { ...config.settings, securityScanEnabled: false };
  writeFileSync(environment.REVISOR_CONFIG_PATH, JSON.stringify(config));
  const run = (args, input) => execFileSync(program("revisor"), ["config", "service-link", ...args],
    { input, encoding: "utf8", env: { ...process.env, ...environment }, stdio: ["pipe", "pipe", "pipe"] });
  run(["set", "--stdin"], JSON.stringify(value));
  expect("the configuration is stored, and only that is shown", run(["status"]) === "configured\n");
};

// Two services find each other in the runtime directory of their user; the server's environment names none.
delete process.env.XDG_RUNTIME_DIR;
const peer = spawn(program("revisor_native_link_peer"), ["concordia", "memoria", "augur", WORKER], { stdio: ["pipe", "pipe", "inherit"] });
const lines = createInterface({ input: peer.stdout })[Symbol.asyncIterator]();
const next = async () => JSON.parse((await lines.next()).value);
const call = (service, operation, params, chain) => { peer.stdin.write(`${JSON.stringify({ service, operation, params, chain })}\n`); return next(); };

try {
  const setup = await next();
  process.env.REVISOR_SERVICE_LINK_NAME = setup.name;
  process.env.REVISOR_SERVICE_LINK_CERNERE_NAME = setup.cernereName;

  const shut = await serve("shut", { "Example/Free": free }, seed);
  expect("without a configuration it stays shut", !shut.output().includes("service link"), shut.output());
  await shut.stop();

  const open = await serve("open", { "Example/Free": free }, seed, configure(setup.config));
  expect("it opens and names its own key", open.output().includes(`own key sha256 ${setup.fingerprint}`), open.output());
  expect("the output holds no secret", !open.output().includes(setup.config.clientSecret) && !open.output().includes("PRIVATE KEY"));
  const [first, second] = open.seeded;

  const page = await call("memoria", LIST, { view: "summary", limit: 1 });
  expect("a page holds the newest one and says that more follow", page.body?.items?.length === 1 && Boolean(page.body.next), page);
  const rest = await call("memoria", LIST, { view: "summary", limit: 1, cursor: page.body?.next });
  const ids = [...(page.body?.items ?? []), ...(rest.body?.items ?? [])].map(({ id }) => id);
  expect("the pages hold every one once", ids.length === 2 && ids.includes(first.id) && ids.includes(second.id) && !rest.body.next, rest);

  const http = await open.send("GET", `/v1/local-prs/${first.id}`);
  const read = await call("concordia", READ, { localPrId: first.id });
  const same = ["id", "number", "title", "status", "checkStatus", "headSha", "updatedAt"].every((key) => read.body?.[key] === http.value.pullRequest[key]);
  expect("one read is the record of the HTTP API", same && read.body.decision?.state === http.value.pullRequest.decision?.state, read);
  expect("the number finds it too", (await call("concordia", READ, { number: first.number })).body?.id === first.id);
  expect("an unknown one has its number", (await call("concordia", READ, { localPrId: "none" })).code === 0x0807);
  expect("a service that is not a caller is refused", (await call("memoria", READ, { localPrId: first.id })).code === 0x0803);

  const registered = await call("concordia", REPOSITORIES, {});
  const listed = (await open.send("GET", "/v1/repositories")).value.repositories;
  expect("the registered repositories are those of the HTTP API", JSON.stringify(registered.body?.repositories.map(({ id, repository, rootPath }) => [id, repository, rootPath]))
    === JSON.stringify(listed.map(({ id, repository, rootPath }) => [id, repository, rootPath])), registered);
  const range = { repositoryId: listed[0].id, from: free.base, to: free.ready };
  const changes = await call("concordia", CHANGES, range, "c-changes");
  const sameRange = (await open.send("GET", `/v1/repositories/${range.repositoryId}/changes?from=${range.from}&to=${range.to}`)).value;
  expect("the changes are those of the HTTP API", changes.state === "succeeded" && changes.data.commits.length === 1 && changes.data.truncated === false
    && ["from", "to", "commits", "pullRequests", "markdown", "notice"].every((key) => JSON.stringify(changes.data[key]) === JSON.stringify(sameRange[key])), changes);
  const lost = await call("concordia", CHANGES, { ...range, to: "none" }, "c-lost");
  expect("a version that is not there is said", lost.units?.["repository-changes-read"] === "failed revision-not-found none", lost);
  const unnamed = await open.send("GET", `/v1/repositories/${range.repositoryId}/changes?to=-v1`);
  expect("what is not the name of a version is refused", unnamed.status === 400 && unnamed.value.code === "REVISOR_INVALID_ARGUMENT", unnamed);
  const versions = await call("concordia", VERSIONS, { services: ["nobody"] }, "c-versions");
  expect("a service that nobody knows fails alone", versions.state === "succeeded" && versions.units.service === "failed service-unknown none"
    && versions.data.failed === 1, versions);

  expect("a report that is not written yet is said", (await call("concordia", REPORT, { localPrId: first.id, part: "review" })).code === 0x0811);
  expect("a review that does not wait cannot be promoted", (await call("concordia", PROMOTE, { localPrId: first.id })).code === 0x0810);
  const run = { source: "augur", headSha: first.headSha, runId: "run-1", decision: "accept", by: "tester", at: "2026-12-26T00:00:00.000Z",
    summary: { total: 1, passed: 1, failed: 0, skipped: 0, error: 0 }, bundle: { kind: "tests", testIds: ["t-1"] }, reportUrl: null, note: null };
  const verified = await call("augur", VERIFY, { number: first.number, ...run });
  const noted = (await open.send("GET", `/v1/local-prs/${first.id}`)).value.pullRequest.externalVerification;
  expect("a verification is recorded", verified.body?.current === true && noted?.recordedAt === verified.body.recordedAt && noted.runId === "run-1", [verified, noted]);
  expect("the same run again is the same record", JSON.stringify(await call("augur", VERIFY, { number: first.number, ...run })) === JSON.stringify(verified));

  // A worker of Concordia waits for a change, whichever process wrote it, and reads what is there.
  const told = await call(WORKER, WAIT, {});
  expect("the first wait says to read everything", told.body?.resync === true && told.body.position >= 1, told);
  const position = ({ body }) => ({ epoch: body.epoch, position: body.position });
  const other = new LocalPrStore({ path: join(open.directory, "revisor.db"), database: resolveDbTarget({}), legacyPath: join(open.directory, "revisor.state.json") });
  const waiting = call(WORKER, WAIT, position(told));
  const wrote = performance.now();
  await other.updatePullRequest(second.id, { advisories: ["別の処理の印"] });
  await other.close();
  const changed = await waiting;
  expect("a write of another process ends the wait", changed.body?.position > told.body.position && changed.body.resync === false
    && performance.now() - wrote < 3000, changed);
  const seen = await call(WORKER, READ, { localPrId: second.id });
  expect("the worker reads the record", seen.body?.advisories?.[0] === "別の処理の印" && seen.body.reviewBasis === null
    && /^[0-9a-f]{16}$/.test(seen.body.basisInForce?.reviewPolicyVersion), seen);
  const configPath = join(open.directory, "config.json");
  const config = JSON.parse(readFileSync(configPath, "utf8"));
  writeFileSync(configPath, JSON.stringify({ ...config, settings: { ...config.settings, autoMergeRiskThreshold: 7 } }));
  const ruled = await call(WORKER, WAIT, position(changed));
  const reread = await call(WORKER, READ, { localPrId: second.id });
  expect("another threshold says to read everything", ruled.body?.resync === true
    && reread.body.updatedAt === seen.body.updatedAt && reread.body.decision.riskThreshold === 7
    && reread.body.basisInForce.decisionPolicyVersion !== seen.body.basisInForce.decisionPolicyVersion
    && reread.body.basisInForce.reviewPolicyVersion === seen.body.basisInForce.reviewPolicyVersion, [ruled, reread]);
  expect("a worker may not close, and Memoria may not wait", (await call(WORKER, CLOSE, { localPrId: first.id, reason: "試験" })).code === 0x0803
    && (await call("memoria", WAIT, {})).code === 0x0803);

  const closed = await call("concordia", CLOSE, { localPrId: first.id, reason: "試験" });
  expect("a closed one cannot be closed again", (await call("concordia", CLOSE, { localPrId: first.id, reason: "試験" })).code === 0x0809);
  const after = await call("concordia", LIST, { view: "summary", state: "open" });
  expect("a write is seen by the next read", closed.body?.prStatus === "closed" && after.body?.items?.map(({ id }) => id).join() === second.id, [closed, after]);

  // The other one is left; its branch is the ready one. A third PR clashes with what it brings.
  const merge = { localPrId: second.id, headSha: second.headSha, deferPush: true };
  const moved = await call("concordia", MERGE, { ...merge, headSha: "0".repeat(40) }, "c-moved");
  expect("a merge of another head is refused", moved.code === 0x080b, moved);
  const merged = await call("concordia", MERGE, merge, "c-merge");
  expect("the merge ends as a chain", merged.state === "succeeded" && merged.data.prStatus === "merged" && merged.data.publication === "deferred"
    && merged.units.settle === "succeeded committed", merged);
  expect("the base has it", free.git("log", "-1", "--format=%s", "main") === second.title, free.git("log", "--oneline", "main"));
  expect("the same chain again is the same merge", JSON.stringify(await call("concordia", MERGE, merge, "c-merge")) === JSON.stringify(merged));

  const submission = { repository: "Example/Free", headRef: "feat/clash", title: "ぶつかる変更", body: "## 実装内容\n- 変更\n\n## 受け入れ条件\n- 動く" };
  const clash = await call("concordia", SUBMIT, submission, "c-clash");
  expect("a submission that clashes ends with its verdict", clash.state === "succeeded" && clash.data.checkStatus === "action_required"
    && clash.units.accept === "succeeded committed" && clash.units.review === "succeeded committed" && clash.units.checks === undefined, clash);
  const report = await call("concordia", REPORT, { localPrId: clash.data.localPrId, part: "review" });
  expect("its report can be read", report.body?.headSha === clash.data.headSha && Array.isArray(JSON.parse(report.body.text).entries), report);
  const again = await call("concordia", SUBMIT, submission, "c-again");
  expect("the same head again is the same pull request", again.data?.localPrId === clash.data.localPrId && again.units.accept === "succeeded none", again);
  const unknown = await call("concordia", SUBMIT, { ...submission, repository: "Example/None" }, "c-none");
  expect("a repository that is not registered is refused", unknown.code === 0x0808, unknown);
  const headless = await call("concordia", SUBMIT, { ...submission, headRef: "feat/none" }, "c-headless");
  expect("a branch that is not there fails the acceptance", headless.units?.accept === "failed head-not-found none", headless);
  const reviewed = await call("concordia", REVIEW, { localPrId: clash.data.localPrId }, "c-review");
  const record = (await open.send("GET", `/v1/local-prs/${clash.data.localPrId}`)).value.pullRequest;
  expect("another review is a chain too, and ends as the record says", reviewed.units?.queue === "succeeded none"
    && reviewed.data.checkStatus === record.checkStatus && !["queued", "running"].includes(record.checkStatus), reviewed);
  const held = await call("concordia", MERGE, { localPrId: clash.data.localPrId, headSha: clash.data.headSha }, "c-held");
  expect("a PR that did not pass stays out", held.units?.gate === "failed gate-not-passed none" && held.data === undefined, held);

  const started = performance.now();
  await open.stop();
  expect("it stops at once", performance.now() - started < 10_000);

  const refused = await serve("bad", {}, null, (environment, directory) => {
    configure(setup.config)(environment, directory);
    process.env.REVISOR_SERVICE_LINK_NAME = "not a name/";
  }).then(() => null, (error) => error.message);
  expect("it does not start when the link cannot open", /exited with 1/.test(refused ?? ""), refused);
} finally {
  peer.stdin.end();
  cleanUp();
}
finish("service link");
