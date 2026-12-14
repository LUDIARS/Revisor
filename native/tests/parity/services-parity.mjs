#!/usr/bin/env node
// Stage 4d parity for the server's store-backed services: seeds a state DB with the Node stores,
// copies it twice, then makes the same calls on the Node LocalPrService / job store / review-work
// view / handoff ledger (one copy) and on `revisor-native services` (the other), and compares the
// results and errors. Records stamped with "now" (updatedAt, recordedAt) compare as a placeholder.
// The list caches are compared by identity: two calls must return the same object on both sides
// or a fresh one on both sides.
//
//   node native/tests/parity/services-parity.mjs --bin <build>/revisor-native
import { spawn } from "node:child_process";
import { cpSync, mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath, pathToFileURL } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);
for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_")) delete process.env[name];
}

const { LocalPrStore } = await load("src/state-store.mjs");
const { JobStore } = await load("src/job-store.mjs");
const { PushHandoffStore } = await load("src/push-handoff-store.mjs");
const { LocalPrService } = await load("src/local-pr-service.mjs");
const { createReviewWorkView } = await load("src/review-work-state.mjs");
const { writeWorkerState } = await load("src/worker-state.mjs");
const { tryAcquireLock } = await load("src/file-lock.mjs");
const { resolveDbTarget } = await load("src/db-target.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const bin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
const show = process.env.PARITY_SHOW === "1";

const HEAD = "a".repeat(40);
const envFor = (directory) => ({
  REVISOR_CONFIG_PATH: join(directory, "config.json"),
  REVISOR_KEY_PATH: join(directory, "config.key"),
});

function quality({ score = 40, functions = [3, 25, 4], orphans = 7 } = {}) {
  return {
    complexity: { score, functions: functions.length },
    functionComplexity: { version: 1, metric: "call-out-degree-plus-one", functions: functions.map((value, index) => ({ name: `f${index}`, value })) },
    projectOrphans: { status: "measured", scope: "project", count: orphans },
  };
}

async function seed(directory) {
  let clock = Date.parse("2026-12-01T00:00:00.000Z");
  let id = 0;
  const options = {
    path: join(directory, "revisor.db"),
    database: resolveDbTarget({}),
    legacyPath: join(directory, "revisor.state.json"),
    now: () => new Date(clock += 60_000).toISOString(),
    createId: () => `id-${++id}`,
  };
  const store = new LocalPrStore(options);
  const jobs = new JobStore({ ...options, legacyPath: join(directory, "revisor.jobs.json") });
  await store.registerRepository({ repository: "Example/Tool", rootPath: "/srv/example-tool", baseRef: "main",
    testCases: [{ name: "unit", command: "npm test" }], hookPath: "/srv/example-tool/.git/hooks/pre-push" });
  await store.registerRepository({ repository: "Example/Other", rootPath: "/srv/example-other", baseRef: "main",
    testCases: [{ name: "unit", command: "make test" }], notify: { merged: ["concordia"] } });
  await store.registerRepository({ repository: "example/quiet", rootPath: "/srv/quiet", baseRef: "trunk", testCases: [] });
  const base = { author: "author", headRef: "feat/x", baseRef: "main", baseSha: "b".repeat(40), body: "本文" };
  const prs = [
    { ...base, repository: "Example/Tool", title: "測定済みの古い PR", status: "merged", checkStatus: "test_ok", headSha: "1".repeat(40),
      reviewedHeadSha: "1".repeat(40), anatomia: { quality: quality({ score: 70, functions: [3, 4], orphans: 1 }) } },
    { ...base, repository: "Example/Tool", title: "測定済みの新しい PR", status: "open", checkStatus: "action_required", headSha: "2".repeat(40).toUpperCase(),
      reviewedHeadSha: "2".repeat(40), anatomia: { quality: quality() }, reviewReport: { version: 1, entries: [{ id: "stage:tests", stage: "tests" }] } },
    { ...base, repository: "example/tool", title: "未測定", status: "open", checkStatus: "test_ok", headSha: "3".repeat(40), reviewedHeadSha: "3".repeat(40) },
    { ...base, repository: "Example/Other", title: "審査中", status: "open", checkStatus: "running", headSha: HEAD, reviewLane: "fast" },
    { ...base, repository: "Example/Other", title: "閉じた PR", status: "closed", checkStatus: "test_ok", headSha: "4".repeat(40),
      reviewedHeadSha: "4".repeat(40), anatomia: { quality: quality({ score: 10 }) } },
    { ...base, repository: "Example/Other", title: "マージ待ち", status: "open", checkStatus: "test_ok", headSha: "5".repeat(40),
      reviewedHeadSha: "5".repeat(40), mergeRisk: { score: 20 }, deferredPublishReason: "github unavailable", publication: { state: "deferred" } },
  ];
  const created = [];
  for (const pr of prs) created.push(await store.createPullRequest(pr));
  await jobs.enqueue({ localPrId: created[3].id, repository: "Example/Other", number: created[3].number, headSha: HEAD, reviewLane: "fast" });
  await jobs.enqueue({ localPrId: created[1].id, repository: "Example/Tool", number: created[1].number, headSha: "2".repeat(40) });
  const claimed = await jobs.claimNext();
  writeWorkerState(jobs.path, { queues: [{ name: "standard", running: 1, waiting: 0, jobs: [claimed?.id ?? null] }] });
  await jobs.close();
  await store.close();
  return created.map((pr) => pr.id);
}

class NodeSide {
  constructor(directory) {
    const options = { path: join(directory, "revisor.db"), database: resolveDbTarget({}), legacyPath: join(directory, "revisor.state.json") };
    const env = envFor(directory);
    this.store = new LocalPrStore(options);
    this.jobs = new JobStore({ ...options, legacyPath: join(directory, "revisor.jobs.json") });
    this.release = tryAcquireLock(`${this.jobs.path}.worker`, { label: "worker" });
    this.service = new LocalPrService({ store: this.store, queue: { state: () => this.jobs.state() }, jobs: this.jobs, env });
    this.workers = createReviewWorkView({ jobsPath: this.jobs.path, kvs: null });
    this.ledger = null;
  }

  async call(name, callArgs) {
    const target = {
      "queue.state": () => this.jobs.state(),
      "reviewWorkers.state": () => this.workers.state(),
      "reviewWorkers.progress": (...rest) => this.workers.progress(...rest),
      pushHandoffLedger: async () => {
        this.ledger ??= await PushHandoffStore.open(this.store.path, { database: this.store.database });
        return undefined;
      },
    }[name];
    if (target) return target(...callArgs);
    if (name.startsWith("pushHandoffLedger.")) return this.ledger[name.slice(18)](...callArgs);
    if (name.startsWith("localPrService.store.")) return this.store[name.slice(21)](...callArgs);
    if (name.startsWith("localPrService.")) return this.service[name.slice(15)](...callArgs);
    throw new Error(`unknown call ${name}`);
  }

  async close() {
    this.release?.();
    await this.ledger?.close();
    await this.jobs.close();
    await this.store.close();
  }
}

class NativeSide {
  constructor(directory) {
    this.child = spawn(bin, ["services"], { stdio: ["pipe", "pipe", "inherit"] });
    this.lines = createInterface({ input: this.child.stdout });
    this.queue = [];
    this.waiters = [];
    this.lines.on("line", (line) => {
      const message = JSON.parse(line);
      const waiter = this.waiters.shift();
      if (waiter) waiter(message);
      else this.queue.push(message);
    });
    this.release = null;
    this.directory = directory;
    this.send({ env: envFor(directory) });
  }

  send(message) { this.child.stdin.write(JSON.stringify(message) + "\n"); }

  next() {
    if (this.queue.length) return Promise.resolve(this.queue.shift());
    return new Promise((resolveMessage) => this.waiters.push(resolveMessage));
  }

  async ready() {
    const message = await this.next();
    if (!message.ready) throw new Error(`native services did not start: ${JSON.stringify(message)}`);
    this.release = tryAcquireLock(join(this.directory, "revisor.db.worker"), { label: "worker" });
  }

  async call(name, callArgs) {
    this.send({ call: name, args: callArgs });
    return this.next();
  }

  async close() {
    this.release?.();
    this.child.stdin.end();
    await new Promise((resolveExit) => this.child.once("exit", resolveExit));
  }
}

function wire(value) {
  if (value === undefined) return { $undefined: true };
  return JSON.parse(JSON.stringify(value, (_, item) => (item instanceof Map ? { $map: [...item] } : item)));
}

/** "now" stamps written while the comparison runs are the clock, not data. */
function clockFree(value, startedAt) {
  return JSON.stringify(value, (_, item) => {
    if (typeof item === "string" && /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z$/.test(item)
      && Date.parse(item) >= startedAt - 1000) return "<now>";
    return item;
  });
}

const seedDirectory = mkdtempSync(join(tmpdir(), "revisor-services-seed-"));
const ids = await seed(seedDirectory);
const nodeDirectory = mkdtempSync(join(tmpdir(), "revisor-services-node-"));
const nativeDirectory = mkdtempSync(join(tmpdir(), "revisor-services-native-"));
cpSync(seedDirectory, nodeDirectory, { recursive: true });
cpSync(seedDirectory, nativeDirectory, { recursive: true });
const startedAt = Date.now();

const node = new NodeSide(nodeDirectory);
const native = new NativeSide(nativeDirectory);
await native.ready();

const [oldMerged, measured, unmeasured, running, closed, mergeable] = ids;
const verification = (headSha) => ({ source: "augur", headSha, decision: "accept", at: "2026-12-01T00:00:00Z",
  summary: { total: 3, passed: 3, failed: 0, skipped: 0, error: 0 } });
const handoff = { id: "handoff-1", repository: "Example/Tool", ref: "refs/heads/feat/x", sha: HEAD };
const steps = [
  ["localPrService.listPullRequests", []],
  ["localPrService.listPullRequests", []],
  ["localPrService.listRepositories", []],
  ["localPrService.listRepositories", []],
  ...ids.map((id) => ["localPrService.getPullRequest", [id]]),
  ["localPrService.getPullRequest", ["missing"]],
  ["localPrService.getRepository", ["Example/Tool"]],
  ["localPrService.getRepository", ["example/TOOL"]],
  ["localPrService.getRepository", ["Example/None"]],
  ["localPrService.testWorkflowProducts", []],
  ["localPrService.readReviewReports", [[measured, unmeasured, "missing"]]],
  ["queue.state", []],
  ["reviewWorkers.state", []],
  ["reviewWorkers.progress", [{ jobs: [] }]],
  ["localPrService.recordExternalVerification", [running, verification(HEAD)]],
  ["localPrService.recordExternalVerification", [mergeable, verification(HEAD)]],
  ["localPrService.recordExternalVerification", [closed, verification("4".repeat(40))]],
  ["localPrService.recordExternalVerification", ["missing", verification(HEAD)]],
  ["localPrService.listPullRequests", []],
  ["localPrService.listPullRequests", []],
  ["localPrService.updateRepositoryNotify", ["Example/Tool", { merged: ["concordia", "discord:ops"] }]],
  ["localPrService.updateRepositoryNotify", ["Example/None", null]],
  ["localPrService.store.getPullRequest", [oldMerged]],
  ["localPrService.store.updatePullRequest", [oldMerged, { bypassMerge: { reason: "outage", at: "2026-12-01T00:00:00.000Z", actor: "cli" } }]],
  ["localPrService.store.updateRepositoryWorkflow", ["Example/Tool", { type: "github" }]],
  ["localPrService.store.updateRepositoryWorkflow", ["Example/None", { type: "github" }]],
  ["localPrService.store.updatePushGuard", ["Example/Tool", { status: "passed", scannedAddedLines: 3, findings: [] }]],
  ["localPrService.store.updatePushGuard", ["Example/None", { status: "passed" }]],
  ["localPrService.store.listRepositories", []],
  ["localPrService.listRepositories", []],
  ["pushHandoffLedger", []],
  ["pushHandoffLedger.find", ["handoff-1"]],
  ["pushHandoffLedger.create", [handoff, "session-a", "digest-1", "2026-12-01T00:00:00.000Z"]],
  ["pushHandoffLedger.create", [handoff, "session-b", "digest-2", "2026-12-01T00:00:01.000Z"]],
  ["pushHandoffLedger.find", ["handoff-1"]],
  ["pushHandoffLedger.transition", ["handoff-1", "awaiting_approval", "approved", { by: "session-a" }, "2026-12-01T00:00:02.000Z"]],
  ["pushHandoffLedger.transition", ["handoff-1", "awaiting_approval", "approved", {}, "2026-12-01T00:00:03.000Z"]],
  ["pushHandoffLedger.find", ["handoff-1"]],
  ["localPrService.listPullRequests", []],
];

let failures = 0;
const identities = new Map();
let previousNode = new WeakMap();
for (const [index, [name, callArgs]] of steps.entries()) {
  let nodeOutcome;
  let nodeObject = null;
  try {
    const value = await node.call(name, structuredClone(callArgs));
    nodeObject = value;
    nodeOutcome = { value: wire(value) };
  } catch (error) {
    nodeOutcome = { error: { name: error.name ?? "Error", message: error.message,
      ...(error.status !== undefined ? { status: error.status } : {}), ...(error.body !== undefined ? { body: error.body } : {}) } };
  }
  const nativeAnswer = await native.call(name, callArgs);
  const nativeOutcome = nativeAnswer.error ? { error: nativeAnswer.error } : { value: nativeAnswer.value };
  const differences = [];
  if (clockFree(nodeOutcome, startedAt) !== clockFree(nativeOutcome, startedAt)) {
    differences.push({ node: nodeOutcome, native: nativeOutcome });
  }
  if (name === "localPrService.listPullRequests") {
    // The same array from Node must mean the same identity from C++, and a new array a new one.
    const sameAsBefore = nodeObject !== null && previousNode.has(nodeObject);
    const known = identities.has(nativeAnswer.identity ?? "");
    if (!nativeAnswer.identity || sameAsBefore !== known) {
      differences.push({ identity: { nodeSameArray: sameAsBefore, nativeIdentity: nativeAnswer.identity ?? null, nativeSeenBefore: known } });
    }
    if (nodeObject) previousNode.set(nodeObject, true);
    if (nativeAnswer.identity) identities.set(nativeAnswer.identity, true);
  }
  if (differences.length) {
    failures += 1;
    console.log(`DIFF step ${index} ${name}`);
    for (const difference of differences) console.log(`  ${JSON.stringify(difference).slice(0, 3000)}`);
  } else if (show) {
    console.log(`ok step ${index} ${name} ${JSON.stringify(nodeOutcome).slice(0, 200)}`);
  }
}

// Calls that need git, a review run or a release are not ported yet and must say so plainly.
for (const name of ["localPrService.mergePullRequest", "localPrService.submitPullRequest", "releaseService.listProjects"]) {
  const answer = await native.call(name, [running]);
  if (answer.error?.message !== `${name} is not available in the native server yet.`) {
    failures += 1;
    console.log(`DIFF not-ported ${name}: ${JSON.stringify(answer)}`);
  }
}

await node.close();
await native.close();
for (const directory of [seedDirectory, nodeDirectory, nativeDirectory]) rmSync(directory, { recursive: true, force: true });
console.log(`services parity: ${steps.length - failures}/${steps.length} calls agree`);
process.exit(failures ? 1 : 0);
