#!/usr/bin/env node
// A review followed as a chain (spec/interface/local-pr.md, local-pr.review) through `revisor-native serve` and the real
// review worker, with an Anatomia that answers when the test lets it: the page's answer comes within a second, the
// server's restart does not lose the review, and a newer review ends the older chain.
//
//   node native/tests/serve/review-chain.mjs --bin <build>/revisor-native
import { mkdirSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { randomUUID } from "node:crypto";
import { checkout, cleanUp, expect, finish, load, root, serve, waitFor } from "./harness.mjs";

const { readSettings, writeSettings } = await load("src/config.mjs");
const free = { ...checkout("Free"), testCases: [{ name: "unit", command: "true" }, { name: "結合テスト", command: "true" }] };
const hold = join(root, "anatomia-waits");
const broken = join(root, "anatomia-is-broken");
mkdirSync(join(root, "Excubitor", "catalog"), { recursive: true });
mkdirSync(join(root, "Anatomia", "bin"), { recursive: true });
writeFileSync(join(root, "Anatomia", "bin", "anatomia.mjs"), `
import { existsSync } from "node:fs";
const [command, sub] = process.argv.slice(2);
if (command === "pr-review") {
  if (existsSync(${JSON.stringify(broken)})) process.exit(1);
  const until = Date.now() + 30000;
  while (existsSync(${JSON.stringify(hold)}) && Date.now() < until) await new Promise((next) => setTimeout(next, 50));
}
const analysis = { availability: { status: "available" }, domain: { hasTargetDomain: true, targetDomains: [{ name: "sample" }], unassignedAnchors: [] },
  quality: { changedFunctions: [], changedOrphans: [], complexity: { score: 100, functions: 1 }, functionComplexity: [] },
  architecture: { verify: { pass: true, gates: [] }, changedViolations: [] } };
const answers = { "pr-review": analysis, review: {}, project: sub === "list" ? { projects: [] } : { id: "p1" } };
console.log(JSON.stringify(answers[command] ?? {}));
`);

// The Praesidium scan and the dependency row are Node's: stand-ins that pass, so that the registered tests run.
const nodeRoot = join(root, "node-root");
mkdirSync(join(nodeRoot, "src", "praesidium"), { recursive: true });
writeFileSync(join(nodeRoot, "src", "praesidium", "cli.mjs"), `console.log(JSON.stringify({ status: "passed", durationMs: 1 }));`);
mkdirSync(join(nodeRoot, "native", "node-bridge"), { recursive: true });
writeFileSync(join(nodeRoot, "native", "node-bridge", "native-deps-check.mjs"), `console.log(JSON.stringify({ row: null }));`);

const configure = (environment) => writeSettings({ ...readSettings(environment), anatomiaFolder: join(root, "Anatomia"),
  securityScanEnabled: false, costValidationSkipReview: true, costValidationSkipGenius: true, costValidationSkipAnatomiaDomain: true,
  concordiaContextEnabled: false }, Object.assign(environment, { REVISOR_NODE_ROOT: nodeRoot }));

/** The page's calls: its session token is in the page. */
async function open() {
  const server = await serve("reviews", { "Example/Free": free }, null, configure);
  const html = await server.page();
  const session = { "x-revisor-session": /nonce="([^"]+)"/.exec(html)[1] };
  const api = (method, path, body) => server.send(method, path, body, session);
  return { ...server, api, retry: (id, chain, fields = {}) =>
    api("POST", `/api/local-prs/${id}/retry`, { ...fields, ctx: { chain, call: "1", unitLimit: 256 } }) };
}
const unit = (answer, name) => answer.value.trace?.find((row) => row.name === name);
/** The first answer `done` accepts, or the last one after ten seconds. */
async function readUntil(api, chain, done) {
  let answer;
  await waitFor(async () => {
    answer = await api("GET", `/api/chains/${chain}/1?afterSeq=0`);
    return done(answer);
  }, 10_000);
  return answer;
}

/** Commits `text` as `file` on feat/ready. */
function move(text, file = "file.txt") {
  free.git("switch", "-q", "feat/ready");
  writeFileSync(join(free.path, file), text);
  free.git("add", file);
  free.git("commit", "-q", "-m", "さらに変更");
  free.git("switch", "-q", "main");
}
// Code, not only text: the registered tests run.
move("export const answer = 42;\n", "answer.mjs");

let server = await open();
try {
  // The analysis fails the first time, so the review after it runs every stage again.
  writeFileSync(broken, "");
  const id = (await server.submit("feat/ready")).value.pullRequest?.id;
  const settled = () => waitFor(async () => {
    const { value } = await server.send("GET", `/v1/local-prs/${id}`);
    return ["queued", "running"].includes(value.pullRequest?.checkStatus) ? null : value.pullRequest;
  }, 30_000);
  expect("the first review ended", Boolean(await settled()), "still running");
  rmSync(broken);

  const chain = randomUUID();
  writeFileSync(hold, "");
  const started = await server.retry(id, chain);
  expect("the review is accepted within two seconds", started.status === 200 && started.value.chainState === "pending" && started.ms < 2000, started);
  expect("its PR is in the data", started.value.data?.localPrId === id, started.value);
  const again = await server.retry(id, chain);
  expect("the same request joins it", again.status === 200 && again.value.chain === chain, again);
  const second = await server.retry(id, randomUUID());
  expect("another review of the same PR is refused", second.status === 409 && second.value.error?.code === "REVISOR_REVIEW_IN_PROGRESS", second);
  const analysis = await readUntil(server.api, chain, (answer) => unit(answer, "head")?.status === "running");
  expect("the stage the worker is in can be read", unit(analysis, "workspace")?.status === "succeeded", analysis);

  await server.stop();
  server = await open();
  const after = await server.api("GET", `/api/chains/${chain}/1?afterSeq=0`);
  expect("a restarted server has the same units", after.value.chainState === "pending"
    && JSON.stringify(after.value) === JSON.stringify(analysis.value), { before: analysis.value, after: after.value });
  rmSync(hold);
  const over = await readUntil(server.api, chain, (answer) => answer.value.chainState !== "pending");
  const record = await settled();
  expect("the chain ends with the PR's verdict", over.value.chainState === "succeeded"
    && over.value.data.checkStatus === record.checkStatus && unit(over, "verdict")?.status === "succeeded", over);
  expect("every stage is named", ["queue", "workspace", "checks", "leakage", "analysis", "head", "tests", "verdict"]
    .every((name) => unit(over, name)?.status === "succeeded"), over.value.trace);

  const bundles = over.value.trace.filter((row) => row.name === "bundle");
  expect("every registered test is a unit with its result", JSON.stringify(bundles.map((row) => [row.key, row.status, row.result?.status]))
    === JSON.stringify([["unit", "succeeded", "passed"], ["test-2", "succeeded", "passed"]]), over.value.trace);
  expect("the setup says which tests follow", JSON.stringify(unit(over, "setup")?.result?.bundles?.map((row) => row.names))
    === JSON.stringify([["unit"], ["結合テスト"]]), unit(over, "setup"));

  // The head moves while the review runs: the review of the new head takes the place of the older one.
  move("ready again\n");
  writeFileSync(hold, "");
  const outrun = randomUUID();
  const next = await server.retry(id, outrun);
  expect("a further review is accepted", next.status === 200, next);
  const held = await readUntil(server.api, outrun, (answer) => unit(answer, "head")?.status === "running");
  expect("it is in the analysis", unit(held, "head")?.status === "running", held);
  move("ready once more\n");
  const newer = randomUUID();
  const replaced = await server.retry(id, newer);
  expect("the new head is accepted", replaced.status === 200, replaced);
  const superseded = await readUntil(server.api, outrun, (answer) => answer.value.chainState !== "pending");
  expect("the chain of the old head is superseded, not passed", superseded.value.chainState === "failed"
    && superseded.value.trace.find((row) => row.unit === "1")?.error?.kind === "superseded" && superseded.value.data.checkStatus !== "test_ok", superseded);
  rmSync(hold);
  const newest = await readUntil(server.api, newer, (answer) => answer.value.chainState !== "pending");
  expect("the review of the new head ends", newest.value.chainState === "succeeded"
    && newest.value.data.headSha === free.git("rev-parse", "feat/ready"), newest);

  const missing = await server.retry("none", randomUUID());
  expect("an unknown PR is named", missing.status === 404 && missing.value.error?.code === "REVISOR_LOCAL_PR_NOT_FOUND", missing);
  const outside = await server.send("GET", `/api/chains/${chain}/1?afterSeq=0`);
  expect("a chain is only read with the page's session", outside.status === 403, outside);
} finally {
  rmSync(hold, { force: true });
  await server.stop();
  cleanUp();
}
finish("review chain");
