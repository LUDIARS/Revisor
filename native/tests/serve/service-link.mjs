#!/usr/bin/env node
// `revisor-native serve` with the link between services: it opens only when it was configured, other services read
// the pull requests of the state DB through it, and a configuration that is not valid stops the start.
//
//   node native/tests/serve/service-link.mjs --bin <build>/revisor-native
import { execFileSync, spawn } from "node:child_process";
import { readFileSync, writeFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { createInterface } from "node:readline";
import { bin, checkout, cleanUp, expect, finish, serve } from "./harness.mjs";

const program = (name) => join(dirname(bin), process.platform === "win32" ? `${name}.exe` : name);
const LIST = 0x0801;
const READ = 0x0802;
const SUBMIT = 0x0803;
const REVIEW = 0x0804;
const MERGE = 0x0805;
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
const configure = (value) => (environment) => {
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
const peer = spawn(program("revisor_native_link_peer"), ["concordia", "memoria"], { stdio: ["pipe", "pipe", "inherit"] });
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

  const closed = await open.send("POST", `/v1/local-prs/${first.id}/close`, { reason: "試験" });
  const after = await call("concordia", LIST, { view: "summary", state: "open" });
  expect("a write is seen by the next read", closed.status === 200 && after.body?.items?.map(({ id }) => id).join() === second.id, [closed, after]);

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

  const refused = await serve("bad", {}, null, (environment) => {
    configure(setup.config)(environment);
    process.env.REVISOR_SERVICE_LINK_NAME = "not a name/";
  }).then(() => null, (error) => error.message);
  expect("it does not start when the link cannot open", /exited with 1/.test(refused ?? ""), refused);
} finally {
  peer.stdin.end();
  cleanUp();
}
finish("service link");
