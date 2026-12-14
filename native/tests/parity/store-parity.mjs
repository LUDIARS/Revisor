#!/usr/bin/env node
// Stage 3 parity for the state DB: runs the cases of test/shared/revisor-db-contract.mjs and
// test/shared/revisor-retention-contract.mjs as step lists against the Node stores (in process)
// and the C++ stores (`revisor-native store`, a line protocol), and fails on any difference.
//
//   node native/tests/parity/store-parity.mjs --bin <build>/revisor-native
//
// Each case runs four times on a fresh database file:
//   node      every store opened in Node (the reference)
//   native    every store opened in C++
//   node/c++  stores opened alternately in Node and C++ on the same file (Node first)
//   c++/node  the same, C++ first
// and compares, step by step, the result (or the error's name and message) and the onEvent events,
// then the database the case leaves: sqlite_master exactly, every table's rows in rowid order,
// blobs decoded (the gzip bytes differ between zlib and Node's zlib build: stored_bytes and body
// are left out, the decoded text and its hash are compared).
//
// Clocks and ids belong to this script, so Node and C++ stores on one file share them. The
// contract's dates move from 2026 to 2031; ISO times before 2029 are the wall clock (the
// retention marks) and read as "<wallclock>". The cases that run writers in parallel
// (Promise.all) run their steps one after another here. PARITY_ONLY=<substring> runs some cases,
// PARITY_SHOW=1 prints every step.
import { spawn } from "node:child_process";
import { createInterface } from "node:readline";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import { gunzipSync } from "node:zlib";
import { DatabaseSync } from "node:sqlite";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const load = (path) => import(pathToFileURL(join(repoRoot, path)).href);

for (const name of Object.keys(process.env)) {
  if (name.startsWith("REVISOR_")) delete process.env[name];
}

const { LocalPrStore } = await load("src/state-store.mjs");
const { JobStore } = await load("src/job-store.mjs");
const { PushHandoffStore } = await load("src/push-handoff-store.mjs");
const { getMeta, openRevisorDb, setMeta, takeCounter } = await load("src/revisor-db.mjs");
const { queryOne } = await load("src/db-port.mjs");
const { convertLegacyBlobs, countLegacyBlobs, readBlob } = await load("src/pull-request-blobs.mjs");
const { applyRetention, planRetention, prepareStateForRetention } = await load("src/retention/retention-sweep.mjs");
const { rotateWorkerLog, workerLogSegmentStart } = await load("src/retention/worker-log-retention.mjs");

const args = process.argv.slice(2);
const binIndex = args.indexOf("--bin");
const nativeBin = resolve(binIndex === -1 ? "native/build/revisor-native" : args[binIndex + 1]);
const only = process.env.PARITY_ONLY ?? "";
const show = process.env.PARITY_SHOW === "1";

// ---- clocks and ids --------------------------------------------------------------------------------

class Sources {
  clocks = new Map();
  ids = new Map();

  clock(name, start, step) {
    this.clocks.set(name, { value: start, step });
  }

  set(name, ms) {
    this.clocks.get(name).value = ms;
  }

  now(name) {
    const clock = this.clocks.get(name);
    clock.value += clock.step;
    return new Date(clock.value).toISOString();
  }

  id(name) {
    const counter = this.ids.get(name) ?? 0;
    this.ids.set(name, counter + 1);
    return `${name}-${counter + 1}`;
  }
}

// ---- values ------------------------------------------------------------------------------------

function plain(value) {
  if (value === undefined) return { $undefined: true };
  if (value instanceof Map) {
    return [...value.entries()].map(([key, entry]) => [key, plain(entry)])
      .sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0));
  }
  if (value instanceof Uint8Array) return { $blob: Buffer.from(value).toString("hex") };
  if (typeof value === "bigint") return Number(value);
  if (Array.isArray(value)) return value.map((entry) => (entry === undefined ? null : plain(entry)));
  if (value && typeof value === "object") {
    const out = {};
    for (const [key, entry] of Object.entries(value)) {
      if (entry !== undefined && typeof entry !== "function") out[key] = plain(entry);
    }
    return out;
  }
  return value;
}

function errorOf(error) {
  return { name: error?.name ?? "Error", message: String(error?.message ?? error) };
}

function fillPatch(patch, current) {
  const out = {};
  for (const [key, value] of Object.entries(patch)) {
    if (value && typeof value === "object" && !Array.isArray(value) && Object.keys(value).length === 1
      && Object.hasOwn(value, "$current")) {
      if (current[value.$current] !== undefined) out[key] = current[value.$current];
    } else {
      out[key] = value;
    }
  }
  return out;
}

// ---- the Node side -----------------------------------------------------------------------------

class NodeSide {
  handles = new Map();

  constructor(sources, events) {
    this.sources = sources;
    this.events = events;
  }

  async open({ handle, kind, path, legacyPath, clock, ids, events }) {
    const options = { path };
    if (legacyPath) options.legacyPath = legacyPath;
    if (clock) options.now = () => this.sources.now(clock);
    if (ids) options.createId = () => this.sources.id(ids);
    if (events) options.onEvent = (event) => this.events.push(plain(event));
    let store;
    if (kind === "pr") store = new LocalPrStore(options);
    else if (kind === "jobs") store = new JobStore(options);
    else if (kind === "handoff") store = await PushHandoffStore.open(path);
    else if (kind === "db") store = await openRevisorDb(path);
    else throw new Error(`unknown kind ${kind}`);
    this.handles.set(handle, { kind, store });
    return undefined;
  }

  async close(name) {
    const handle = this.handles.get(name);
    this.handles.delete(name);
    await handle?.store.close();
  }

  async closeAll() {
    for (const name of [...this.handles.keys()]) await this.close(name);
  }

  database(handle) {
    return handle.kind === "db" ? handle.store : null;
  }

  async call(handleName, method, callArgs, tx = null) {
    const handle = this.handles.get(handleName);
    if (!tx && handle.kind === "pr") {
      if (method === "updatePullRequestWith") {
        const [id, patch] = callArgs;
        return handle.store.updatePullRequestWith(id, (current) => fillPatch(patch, current));
      }
      return handle.store[method](...callArgs);
    }
    if (!tx && (handle.kind === "jobs" || handle.kind === "handoff")) return handle.store[method](...callArgs);
    const db = this.database(handle);
    const executor = tx ?? db;
    switch (method) {
      case "query": return executor.query(callArgs[0], callArgs[1] ?? []);
      case "exec": return executor.exec(callArgs[0], callArgs[1] ?? []);
      case "queryOne": return queryOne(executor, callArgs[0], callArgs[1] ?? []);
      case "getMeta": return getMeta(executor, callArgs[0]);
      case "setMeta": return setMeta(executor, callArgs[0], callArgs[1]);
      case "takeCounter": return takeCounter(executor, callArgs[0]);
      case "readBlob": return readBlob(executor, callArgs[0], callArgs[1]);
      case "countLegacyBlobs": return countLegacyBlobs(executor);
      case "convertLegacyBlobs": {
        const fixed = callArgs[0]?.nowFixed;
        return convertLegacyBlobs(db, fixed ? { now: () => fixed } : {});
      }
      case "planRetention": return planRetention(db, { nowMs: callArgs[0].nowMs });
      case "applyRetention": return applyRetention(db, { nowMs: callArgs[0].nowMs });
      default: throw new Error(`unknown db method ${method}`);
    }
  }

  async transaction(message) {
    const handle = this.handles.get(message.handle);
    const db = this.database(handle);
    return db.transaction(async (tx) => {
      const results = [];
      for (const step of message.steps ?? []) {
        if (step.tx) {
          results.push(await this.transaction(step.tx));
          continue;
        }
        results.push(await this.call(message.handle, step.method, step.args ?? [], step.outer ? null : tx));
      }
      if (message.throw) throw new Error(message.throw);
      return results;
    }, message.mode ? { mode: message.mode } : undefined);
  }

  async step(message) {
    switch (message.op) {
      case "open": return this.open(message);
      case "close": return this.close(message.handle);
      case "call": return this.call(message.handle, message.method, message.args ?? []);
      case "tx": return this.transaction(message);
      case "prepareStateForRetention": return prepareStateForRetention({ path: message.path });
      case "rotateWorkerLog": return rotateWorkerLog(message.path, {
        nowMs: message.nowMs,
        ...(message.maxAgeDays === undefined ? {} : { maxAgeDays: message.maxAgeDays }),
        ...(message.maxBytes === undefined ? {} : { maxBytes: message.maxBytes }),
      });
      case "workerLogSegmentStart": return workerLogSegmentStart(message.path);
      default: throw new Error(`unknown op ${message.op}`);
    }
  }

  async run(message) {
    try {
      return { result: plain(await this.step(message)) };
    } catch (error) {
      return { error: errorOf(error) };
    }
  }
}

// ---- the C++ side ------------------------------------------------------------------------------

class NativeSide {
  constructor(sources, events) {
    this.sources = sources;
    this.events = events;
    this.child = spawn(nativeBin, ["store"], { stdio: ["pipe", "pipe", "inherit"] });
    this.lines = createInterface({ input: this.child.stdout })[Symbol.asyncIterator]();
  }

  async run(message) {
    const wire = message.op === "open" ? { ...message, pid: process.pid } : message;
    this.child.stdin.write(`${JSON.stringify(wire)}\n`);
    for (;;) {
      const { value, done } = await this.lines.next();
      if (done) throw new Error("revisor-native store ended early");
      const reply = JSON.parse(value);
      if (reply.ask === "now") this.child.stdin.write(`${JSON.stringify({ value: this.sources.now(reply.source) })}\n`);
      else if (reply.ask === "id") this.child.stdin.write(`${JSON.stringify({ value: this.sources.id(reply.source) })}\n`);
      else if (reply.event) this.events.push(reply.event);
      else return reply;
    }
  }

  async end() {
    this.child.stdin.end();
    await new Promise((done) => this.child.on("close", done));
  }
}

// ---- the database a case leaves ---------------------------------------------------------------

function dumpDatabase(path) {
  let db;
  try {
    db = new DatabaseSync(path, { readOnly: true });
  } catch (error) {
    return { unreadable: error.message };
  }
  try {
    const master = db.prepare("SELECT type, name, tbl_name, sql FROM sqlite_master ORDER BY rowid").all().map(plain);
    const tables = {};
    for (const { name } of master.filter((row) => row.type === "table" && !row.name.startsWith("sqlite_"))) {
      let rows;
      try {
        rows = db.prepare(`SELECT * FROM "${name}" ORDER BY rowid`).all();
      } catch {
        rows = db.prepare(`SELECT * FROM "${name}" ORDER BY 1`).all();
      }
      tables[name] = rows.map((row) => {
        const copy = { ...row };
        if (name === "pull_request_blobs") {
          copy.text = Buffer.from(gunzipSync(row.body)).toString("utf8");
          delete copy.body;
          delete copy.stored_bytes;
        }
        return plain(copy);
      });
    }
    return { master, tables };
  } finally {
    db.close();
  }
}

// ---- normalisation -----------------------------------------------------------------------------

function normalize(value) {
  return JSON.parse(JSON.stringify(value)
    .replace(/\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z/g, (iso) => (Number(iso.slice(0, 4)) < 2029 ? "<wallclock>" : iso))
    .replace(/[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}/g, "<uuid>"));
}

// ---- running a case ----------------------------------------------------------------------------

const MODES = ["node", "native", "node/c++", "c++/node"];

async function runCase(testCase, mode) {
  const directory = mkdtempSync(join(tmpdir(), "revisor-store-parity-"));
  const path = join(directory, "revisor.db");
  const sources = new Sources();
  const events = [];
  const node = new NodeSide(sources, events);
  const native = new NativeSide(sources, events);
  const owner = new Map();
  let opened = 0;
  const sideFor = () => {
    const index = opened++;
    if (mode === "node") return node;
    if (mode === "native") return native;
    const nodeFirst = mode === "node/c++";
    return (index % 2 === 0) === nodeFirst ? node : native;
  };
  const transcript = [];
  try {
    for (const raw of testCase.steps(path, directory)) {
      if (raw.op === "clock") {
        sources.clock(raw.name, raw.start, raw.step);
        continue;
      }
      if (raw.op === "setClock") {
        sources.set(raw.name, raw.ms);
        continue;
      }
      if (raw.op === "writeText") {
        writeFileSync(raw.path, raw.text, "utf8");
        continue;
      }
      if (raw.op === "readText") {
        let text;
        try {
          text = readFileSync(raw.path, "utf8");
        } catch (error) {
          text = { error: error.code };
        }
        transcript.push({ step: raw, result: text });
        continue;
      }
      let side;
      if (raw.op === "open") {
        side = sideFor();
        owner.set(raw.handle, side);
      } else if (raw.handle) {
        side = owner.get(raw.handle);
      } else {
        side = sideFor();
      }
      const message = raw.op === "open" ? { path, ...raw } : raw;
      const before = events.length;
      const reply = await side.run(message);
      if (raw.op === "close") owner.delete(raw.handle);
      const entry = { step: raw, ...reply, events: events.slice(before) };
      if (show) console.log(mode, testCase.name, JSON.stringify(entry));
      transcript.push(entry);
    }
  } finally {
    await node.closeAll();
    await native.end();
  }
  const database = dumpDatabase(testCase.database ? testCase.database(directory) : path);
  rmSync(directory, { recursive: true, force: true });
  return normalize(JSON.parse(JSON.stringify({ transcript, database }).split(directory).join("<dir>")));
}

function firstDifference(left, right, where = "") {
  if (JSON.stringify(left) === JSON.stringify(right)) return null;
  if (left && right && typeof left === "object" && typeof right === "object" && Array.isArray(left) === Array.isArray(right)) {
    const keys = Array.isArray(left)
      ? Array.from({ length: Math.max(left.length, right.length) }, (_, index) => index)
      : [...new Set([...Object.keys(left), ...Object.keys(right)])];
    for (const key of keys) {
      const found = firstDifference(left[key], right[key], `${where}/${key}`);
      if (found) return found;
    }
    if (!Array.isArray(left)) return { where: `${where} (key order)`, left: Object.keys(left), right: Object.keys(right) };
  }
  return { where, left, right };
}

// ---- the cases ---------------------------------------------------------------------------------

const DAY = 86_400_000;
const HEAD = "a".repeat(40);
const BASE = "b".repeat(40);
const DB_START = Date.parse("2031-12-01T00:00:00.000Z");
const RETENTION_START = Date.parse("2031-01-01T00:00:00.000Z");

const open = (handle, kind, extra = {}) => ({ op: "open", handle, kind, ...extra });
const call = (handle, method, ...callArgs) => ({ op: "call", handle, method, args: callArgs });
const tx = (handle, steps, extra = {}) => ({ op: "tx", handle, steps, ...extra });
const close = (handle) => ({ op: "close", handle });
const step = (method, ...callArgs) => ({ method, args: callArgs });
const outer = (method, ...callArgs) => ({ method, args: callArgs, outer: true });

function pullRequestInput(overrides = {}) {
  return {
    repository: "LUDIARS/Product", title: "Local PR", body: "", author: "neco",
    headRef: "feat/local", baseRef: "main", headSha: HEAD, baseSha: BASE, ...overrides,
  };
}

function retentionInput(overrides = {}) {
  return pullRequestInput({
    body: "quoted conversation",
    sessionId: "session-1",
    assignees: ["someone"],
    reviewers: ["another"],
    sourceLinks: [{ label: "chat", url: "https://example.invalid/thread" }],
    ...overrides,
  });
}

function jobRequest(overrides = {}) {
  return { localPrId: "pr-1", repository: "LUDIARS/Product", number: 1, headSha: "aaa", ...overrides };
}

const dbClock = () => ({ op: "clock", name: "clock", start: DB_START, step: 1_000 });

/** A store on the shared clock and the named id counter. */
const store = (handle, kind, ids, extra = {}) => open(handle, kind, { clock: "clock", ids, ...extra });

const repository = { repository: "LUDIARS/Product", rootPath: "C:/work/Product", baseRef: "main", testCases: [{ name: "unit" }] };

const dbCases = [
  {
    name: "the port reports its kind, commits and rolls back",
    steps: () => [
      open("db", "db"),
      tx("db", [step("exec", "INSERT INTO meta (key, value) VALUES (?, ?)", ["contract-a", "1"]),
        step("query", "SELECT value FROM meta WHERE key = ?", ["contract-a"])]),
      tx("db", [step("exec", "INSERT INTO meta (key, value) VALUES (?, ?)", ["contract-b", "1"])], { throw: "boom" }),
      call("db", "getMeta", "contract-b"),
      call("db", "getMeta", "contract-a"),
    ],
  },
  {
    name: "a row-lock transaction commits, rolls back and reports its mode",
    steps: () => [
      open("db", "db"),
      tx("db", [step("exec", "INSERT INTO meta (key, value) VALUES (?, ?)", ["rows-a", "1"])], { mode: "rows" }),
      tx("db", [step("exec", "INSERT INTO meta (key, value) VALUES (?, ?)", ["rows-b", "1"])], { mode: "rows", throw: "boom" }),
      call("db", "getMeta", "rows-a"),
      call("db", "getMeta", "rows-b"),
      tx("db", [], { mode: "table" }),
    ],
  },
  {
    name: "exec counts the changed rows and upserts keep one row",
    steps: () => [
      open("db", "db"),
      call("db", "setMeta", "contract-upsert", "1"),
      call("db", "setMeta", "contract-upsert", "2"),
      call("db", "getMeta", "contract-upsert"),
      call("db", "exec", "UPDATE meta SET value = ? WHERE key LIKE ?", ["x", "contract-%"]),
      call("db", "exec", "DELETE FROM meta WHERE key = ?", ["missing"]),
    ],
  },
  {
    name: "a question mark inside a literal or a value is not a parameter",
    steps: () => [
      open("db", "db"),
      call("db", "exec", "INSERT INTO meta (key, value) VALUES (?, 'literal ?')", ["contract-q"]),
      call("db", "exec", "INSERT INTO meta (key, value) VALUES (?, ?)", ["contract-q2", "value ? with ?"]),
      call("db", "getMeta", "contract-q"),
      call("db", "getMeta", "contract-q2"),
    ],
  },
  {
    name: "counts come back as numbers",
    steps: () => [
      open("db", "db"),
      call("db", "setMeta", "contract-count", "1"),
      call("db", "queryOne", "SELECT count(*) AS count FROM meta WHERE key = ?", ["contract-count"]),
    ],
  },
  {
    name: "the outer port cannot be used inside a transaction",
    steps: () => [
      open("db", "db"),
      tx("db", [outer("query", "SELECT 1 AS one")]),
      tx("db", [{ tx: { handle: "db", steps: [] } }]),
    ],
  },
  {
    name: "counters start at 1 and never hand out a number twice",
    steps: () => [
      open("db", "db"),
      tx("db", [step("takeCounter", "nextFastLaneSequence")]),
      tx("db", [step("takeCounter", "nextFastLaneSequence")]),
      tx("db", [step("takeCounter", "nextFastLaneSequence")]),
    ],
  },
  {
    name: "JSON records keep NUL, CRLF, quotes and non-BMP text exactly",
    steps: () => [
      dbClock(),
      store("a", "pr", "pr"),
      call("a", "createPullRequest", pullRequestInput({
        title: "nul \u0000 crlf \r\n quote ' \" backslash \\ emoji \u{1F600} ?", body: "\u0000".repeat(3),
      })),
      store("b", "pr", "pr"),
      call("b", "getPullRequest", "pr-1"),
    ],
  },
  {
    name: "repositories register once, match case-insensitively and update in place",
    steps: () => [
      dbClock(),
      store("a", "pr", "repo"),
      call("a", "registerRepository", repository),
      call("a", "registerRepository", { ...repository, repository: "ludiars/product" }),
      call("a", "listRepositories"),
      call("a", "updateRepositoryWorkflow", "LUDIARS/Product", "plain"),
      store("b", "pr", "repo"),
      call("b", "getRepository", "LUDIARS/PRODUCT"),
      call("a", "updateRepositoryWorkflow", "LUDIARS/Missing", "plain"),
      call("a", "findRepositoryByPath", "C:/work/Product"),
      call("b", "updateRepositoryNotify", "LUDIARS/Product", { discord: true }),
    ],
  },
  {
    name: "pull requests share one number sequence, deduplicate by head and emit events",
    steps: () => [
      dbClock(),
      store("a", "pr", "pr", { events: true }),
      call("a", "createPullRequest", pullRequestInput()),
      call("a", "createPullRequest", pullRequestInput({ repository: "LUDIARS/Other", headSha: "c".repeat(40) })),
      call("a", "createPullRequestIfAbsent", pullRequestInput()),
      call("a", "createPullRequestIfAbsent", pullRequestInput({ headSha: "d".repeat(40) })),
      store("b", "pr", "pr", { events: true }),
      call("b", "createPullRequestIfAbsent", pullRequestInput({ headSha: "d".repeat(40) })),
      call("b", "findExactPullRequest", "ludiars/product", "D".repeat(40)),
    ],
  },
  {
    name: "parallel writers from two stores never share a number",
    steps: () => [
      dbClock(),
      store("left", "pr", "pr"),
      store("right", "pr", "pr"),
      ...Array.from({ length: 12 }, (_, index) =>
        call(index % 2 === 0 ? "left" : "right", "createPullRequest", pullRequestInput({ headSha: `${index}`.padStart(40, "0") }))),
      call("left", "listPullRequests"),
    ],
  },
  {
    name: "updates apply patches, keep 50 events and leave the record intact",
    steps: () => [
      dbClock(),
      store("a", "pr", "pr"),
      call("a", "createPullRequest", pullRequestInput()),
      call("a", "updatePullRequestWith", "pr-1", { checkStatus: "running", seen: { $current: "number" } }),
      call("a", "updatePullRequestWith", "pr-1", {}),
      ...Array.from({ length: 55 }, (_, index) => call(index % 3 ? "a" : "a", "appendPullRequestEvent", "pr-1", { event: "note", message: `m${index}` })),
      store("b", "pr", "pr"),
      call("b", "getPullRequest", "pr-1"),
      call("a", "updatePullRequest", "missing", { title: "x" }),
      call("b", "updatePushGuard", "LUDIARS/Product", { enabled: true }),
    ],
  },
  {
    name: "analysis and review reports live apart from the list records",
    steps: () => [
      dbClock(),
      store("a", "pr", "pr"),
      call("a", "createPullRequest", pullRequestInput()),
      call("a", "updatePullRequest", "pr-1", {
        anatomia: { functions: [{ name: "f", complexity: 3 }] }, reviewReport: { version: 7, body: "report ?" },
      }),
      call("a", "listPullRequests"),
      store("b", "pr", "pr"),
      call("b", "getPullRequest", "pr-1"),
      call("a", "getPullRequestAnatomia", "pr-1"),
      call("a", "readReviewReports", ["pr-1", "missing"]),
      call("a", "updatePullRequest", "pr-1", { anatomia: null, reviewReport: null }),
      call("b", "getPullRequest", "pr-1"),
    ],
  },
  {
    name: "the list version moves with PR and repository writes, not with job writes",
    steps: () => [
      dbClock(),
      store("a", "pr", "id"),
      store("jobs", "jobs", "id"),
      call("a", "listVersion"),
      call("a", "listVersion"),
      call("a", "createPullRequest", pullRequestInput()),
      call("a", "listVersion"),
      call("jobs", "enqueue", jobRequest({ localPrId: "id-1" })),
      call("a", "listVersion"),
      call("a", "registerRepository", { repository: "LUDIARS/Product", rootPath: "C:/p", baseRef: "main", testCases: [{ name: "u" }] }),
      call("a", "listVersion"),
      store("other", "pr", "id"),
      call("other", "updatePullRequest", "id-1", { title: "changed elsewhere" }),
      call("a", "listVersion"),
    ],
  },
  {
    name: "the test workflow projection and merged lookups read one snapshot",
    steps: () => [
      dbClock(),
      store("a", "pr", "id"),
      call("a", "registerRepository", { repository: "LUDIARS/Product", rootPath: "C:/p", baseRef: "main", testCases: [{ name: "u" }] }),
      call("a", "createPullRequest", pullRequestInput()),
      call("a", "updatePullRequest", "id-2", { checkStatus: "test_ok", reviewedHeadSha: HEAD }),
      call("a", "testWorkflowProducts"),
      call("a", "findMergedPullRequestByHead", "LUDIARS/Product", HEAD),
      store("b", "pr", "id"),
      call("b", "updatePullRequest", "id-2", { status: "merged" }),
      call("a", "findMergedPullRequestByHead", "ludiars/product", HEAD.toUpperCase()),
    ],
  },
  {
    name: "the queue deduplicates, claims fast before standard and settles once",
    steps: () => [
      dbClock(),
      store("jobs", "jobs", "job"),
      call("jobs", "enqueue", jobRequest({ localPrId: "pr-s", number: 1, headSha: "s" })),
      call("jobs", "enqueue", jobRequest({ localPrId: "pr-s", number: 1, headSha: "s" })),
      call("jobs", "enqueue", jobRequest({ localPrId: "pr-f1", number: 2, headSha: "f1", reviewLane: "fast" })),
      store("other", "jobs", "job"),
      call("other", "enqueue", jobRequest({ localPrId: "pr-f2", number: 3, headSha: "f2", reviewLane: "fast" })),
      call("jobs", "state"),
      call("other", "claimNext"),
      call("jobs", "claimNext"),
      call("other", "claimNext"),
      call("jobs", "claimNext"),
      call("jobs", "settle", "job-1", { status: "completed" }),
      call("other", "settle", "job-1", { status: "failed", error: "late" }),
      call("other", "get", "job-1"),
      call("jobs", "list"),
    ],
  },
  {
    name: "promotion joins the tail of the fast lane",
    steps: () => [
      dbClock(),
      store("jobs", "jobs", "job"),
      call("jobs", "enqueue", jobRequest({ localPrId: "pr-s", headSha: "s" })),
      call("jobs", "enqueue", jobRequest({ localPrId: "pr-f", number: 2, headSha: "f", reviewLane: "fast" })),
      store("other", "jobs", "job"),
      call("other", "promote", "pr-s"),
      call("jobs", "claimNext", { reviewLane: "standard" }),
      call("jobs", "claimNext"),
      call("other", "claimNext"),
      call("jobs", "promote", "pr-missing"),
    ],
  },
  {
    name: "the previous review rides with the queued job and is dropped once settled",
    steps: () => [
      dbClock(),
      store("jobs", "jobs", "job"),
      call("jobs", "enqueue", jobRequest({ previousReview: { id: "pr-1", jobId: "job-old", reviewReport: { body: "x".repeat(20_000) } } })),
      store("other", "jobs", "job"),
      call("other", "list"),
      call("other", "claimNext"),
      call("jobs", "settle", "job-1", { status: "completed" }),
      call("other", "get", "job-1"),
    ],
  },
  {
    name: "abandoning ends only the jobs of that PR and settled jobs are not trimmed by count",
    steps: () => [
      dbClock(),
      store("jobs", "jobs", "job"),
      call("jobs", "enqueue", jobRequest({ localPrId: "pr-a", headSha: "a1" })),
      call("jobs", "enqueue", jobRequest({ localPrId: "pr-b", number: 2, headSha: "b1" })),
      store("other", "jobs", "job"),
      call("other", "abandonForLocalPr", "pr-a", "stalled"),
      call("jobs", "enqueue", jobRequest({ localPrId: "pr-c", number: 3, headSha: "c1" })),
      call("other", "list"),
      call("other", "state"),
    ],
  },
  {
    name: "parallel claims from two queues never take the same job",
    steps: () => [
      dbClock(),
      store("left", "jobs", "job"),
      store("right", "jobs", "job"),
      ...Array.from({ length: 8 }, (_, index) =>
        call(index % 2 ? "right" : "left", "enqueue", jobRequest({ localPrId: `pr-${index}`, number: index, headSha: `h${index}` }))),
      ...Array.from({ length: 10 }, (_, index) => call(index % 2 ? "left" : "right", "claimNext")),
    ],
  },
  {
    name: "the push handoff ledger records one attempt and refuses a stale transition",
    steps: () => [
      open("first", "handoff"),
      call("first", "create", { id: "operation", reason: "replace" }, "session", "digest", "2031-12-01T00:00:00Z"),
      call("first", "transition", "operation", "awaiting_approval", "attempting", { step: 1 }, "2031-12-01T00:01:00Z"),
      open("second", "handoff"),
      call("second", "create", { id: "operation", reason: "changed" }, "other", "different", "later"),
      call("second", "find", "operation"),
      call("second", "transition", "operation", "approved", "attempting", {}, "later"),
      call("first", "find", "missing"),
    ],
  },
];

const retentionSetup = (path) => [
  { op: "clock", name: "clock", start: RETENTION_START, step: 1 },
  store("store", "pr", "pr"),
  store("jobs", "jobs", "job"),
  call("store", "ready"),
  call("jobs", "ready"),
  { op: "prepareStateForRetention", path },
  open("db", "db"),
];

const retentionCases = [
  {
    name: "analysis and review reports are stored compressed with their hash and attempt",
    steps: (path) => [
      ...retentionSetup(path),
      call("store", "createPullRequest", retentionInput()),
      call("store", "updatePullRequest", "pr-1", {
        jobId: "job-7",
        anatomia: { quality: { functions: Array.from({ length: 500 }, (_, index) => ({ name: `f${index}`, complexity: 3 })) } },
        reviewReport: { version: 1, attemptId: "job-7", headSha: "h", entries: [{ id: "e", content: "x\u0000y \u{1F600}" }] },
      }),
      call("db", "query", "SELECT kind, attempt_id, encoding, sha256, raw_bytes FROM pull_request_blobs"
        + " WHERE pull_request_id = ? ORDER BY kind", ["pr-1"]),
      call("db", "query", "SELECT kind, stored_bytes < raw_bytes AS smaller FROM pull_request_blobs ORDER BY kind"),
      call("db", "countLegacyBlobs"),
      call("store", "getPullRequest", "pr-1"),
    ],
  },
  {
    name: "appending an event does not read or rewrite the blobs",
    steps: (path) => [
      ...retentionSetup(path),
      call("store", "createPullRequest", retentionInput()),
      call("store", "updatePullRequest", "pr-1", { anatomia: { a: 1 }, reviewReport: { version: 1, body: "r" } }),
      call("db", "query", "SELECT kind, updated_at FROM pull_request_blobs ORDER BY kind"),
      call("store", "appendPullRequestEvent", "pr-1", { event: "e", message: "m" }),
      call("db", "query", "SELECT kind, updated_at FROM pull_request_blobs ORDER BY kind"),
      call("store", "getPullRequest", "pr-1"),
      call("store", "listPullRequests"),
    ],
  },
  {
    name: "rows left in the version 1 text tables win on read and are moved by the conversion",
    steps: (path) => [
      ...retentionSetup(path),
      call("store", "createPullRequest", retentionInput({ title: "legacy" })),
      call("store", "updatePullRequest", "pr-1", { jobId: "job-old", anatomia: { stale: true } }),
      call("db", "exec", "INSERT INTO pull_request_anatomia (id, record) VALUES (?, ?)", ["pr-1", JSON.stringify({ fresh: true })]),
      call("db", "exec", "INSERT INTO pull_request_review_reports (id, record) VALUES (?, ?)",
        ["pr-1", JSON.stringify({ version: 1, attemptId: "job-old", body: "legacy ?" })]),
      call("db", "exec", "INSERT INTO pull_request_anatomia (id, record) VALUES (?, ?)", ["no-such-pr", "{}"]),
      call("db", "readBlob", "pr-1", "anatomia"),
      call("db", "readBlob", "missing", "review_report"),
      call("db", "readBlob", "pr-1", "other"),
      call("db", "countLegacyBlobs"),
      call("db", "convertLegacyBlobs", { nowFixed: "2031-02-01T00:00:00.000Z" }),
      call("store", "getPullRequest", "pr-1"),
      call("db", "query", "SELECT kind, attempt_id FROM pull_request_blobs WHERE pull_request_id = ? ORDER BY kind", ["pr-1"]),
      call("db", "queryOne", "SELECT 1 AS present FROM pull_request_blobs WHERE pull_request_id = ?", ["no-such-pr"]),
    ],
  },
  {
    name: "a blob whose body does not match its hash is refused",
    steps: (path) => [
      ...retentionSetup(path),
      call("store", "createPullRequest", retentionInput()),
      call("store", "updatePullRequest", "pr-1", { anatomia: { a: 1 } }),
      call("db", "exec", "UPDATE pull_request_blobs SET sha256 = ? WHERE pull_request_id = ?", ["0".repeat(64), "pr-1"]),
      call("store", "getPullRequest", "pr-1"),
      call("db", "exec", "UPDATE pull_request_blobs SET encoding = ? WHERE pull_request_id = ?", ["brotli", "pr-1"]),
      call("store", "getPullRequest", "pr-1"),
    ],
  },
  {
    name: "the retention drops blobs at 90 days, identifiers at 180 days and records at one year",
    steps: (path) => {
      const evaluatedAt = RETENTION_START + 400 * DAY;
      let number = 0;
      const make = (title, at, patch = {}) => {
        number += 1;
        return [
          { op: "setClock", name: "clock", ms: at },
          call("store", "createPullRequest", retentionInput({ title, headSha: title.padEnd(40, "0") })),
          call("store", "updatePullRequest", `pr-${number}`, { anatomia: { a: title }, reviewReport: { version: 1, body: title }, ...patch }),
        ];
      };
      return [
        ...retentionSetup(path),
        ...make("recent", evaluatedAt - 10 * DAY),
        ...make("ninety", evaluatedAt - 100 * DAY),
        ...make("half", evaluatedAt - 200 * DAY, { status: "merged", bypassMerge: { reason: "r", actor: "operator", at: "x" } }),
        ...make("old", evaluatedAt - 380 * DAY, { status: "closed" }),
        ...make("merged", evaluatedAt - 370 * DAY, { status: "merged", mergedAt: new Date(evaluatedAt - 370 * DAY).toISOString() }),
        { op: "setClock", name: "clock", ms: evaluatedAt - DAY },
        call("store", "appendPullRequestEvent", "pr-5", { event: "publish", message: "published later" }),
        ...make("busy", evaluatedAt - 380 * DAY),
        call("jobs", "enqueue", { localPrId: "pr-6", repository: "LUDIARS/Product", number: 6, headSha: "busy" }),
        { op: "setClock", name: "clock", ms: evaluatedAt },
        call("db", "planRetention", { nowMs: evaluatedAt }),
        call("db", "applyRetention", { nowMs: evaluatedAt }),
        call("db", "getMeta", "retention.last_success_at"),
        ...["pr-1", "pr-2", "pr-3", "pr-4", "pr-5", "pr-6"].map((id) => call("store", "getPullRequest", id)),
        call("store", "listPullRequests"),
        call("db", "applyRetention", { nowMs: evaluatedAt }),
        call("db", "planRetention", { nowMs: evaluatedAt + 400 * DAY }),
      ];
    },
  },
  {
    name: "the retention removes settled jobs after 30 days and keeps running ones",
    steps: (path) => [
      ...retentionSetup(path),
      { op: "setClock", name: "clock", ms: RETENTION_START },
      call("jobs", "enqueue", { localPrId: "pr-1", repository: "r", number: 1, headSha: "s1",
        previousReview: { id: "pr-1", jobId: "job-0", reviewReport: { body: "x" } } }),
      call("jobs", "enqueue", { localPrId: "pr-2", repository: "r", number: 2, headSha: "s2" }),
      call("jobs", "claimNext"),
      call("jobs", "claimNext"),
      call("jobs", "settle", "job-1", { status: "completed" }),
      { op: "setClock", name: "clock", ms: RETENTION_START + 25 * DAY },
      call("jobs", "enqueue", { localPrId: "pr-3", repository: "r", number: 3, headSha: "s3" }),
      call("jobs", "settle", "job-3", { status: "failed", error: "e" }),
      call("db", "planRetention", { nowMs: RETENTION_START + 40 * DAY }),
      call("db", "applyRetention", { nowMs: RETENTION_START + 40 * DAY }),
      call("jobs", "get", "job-1"),
      call("jobs", "get", "job-2"),
      call("jobs", "get", "job-3"),
    ],
  },
  {
    name: "push handoffs keep only a marker after 30 days and the marker still refuses a reused id",
    steps: (path) => [
      ...retentionSetup(path),
      open("ledger", "handoff"),
      call("ledger", "create", { id: "op-old", repository: "LUDIARS/Product", reason: "why" }, "session-a", "digest-a", "2031-01-01T00:00:00.000Z"),
      call("ledger", "transition", "op-old", "awaiting_approval", "rejected", { approval: "a" }, "2031-01-01T00:00:01.000Z"),
      call("ledger", "create", { id: "op-new", repository: "LUDIARS/Product", reason: "why" }, "session-b", "digest-b", "2031-02-20T00:00:00.000Z"),
      call("db", "applyRetention", { nowMs: Date.parse("2031-03-01T00:00:00.000Z") }),
      call("ledger", "find", "op-old"),
      call("ledger", "create", { id: "op-old" }, "session-a", "digest-a", "2031-03-02T00:00:00.000Z"),
      call("ledger", "find", "op-new"),
      call("db", "applyRetention", { nowMs: Date.parse("2032-01-10T00:00:00.000Z") }),
      call("ledger", "find", "op-old"),
    ],
  },
  {
    name: "the worker log starts a segment, rotates by age and by size",
    steps: (path, directory) => {
      const log = join(directory, "revisor.worker.log");
      const start = Date.parse("2031-05-01T00:00:00.000Z");
      return [
        { op: "workerLogSegmentStart", path: log },
        { op: "rotateWorkerLog", path: log, nowMs: start },
        { op: "readText", path: log },
        { op: "workerLogSegmentStart", path: log },
        { op: "rotateWorkerLog", path: log, nowMs: start + 13 * DAY },
        { op: "rotateWorkerLog", path: log, nowMs: start + 15 * DAY },
        { op: "readText", path: log },
        { op: "rotateWorkerLog", path: log, nowMs: start + 16 * DAY, maxBytes: 10 },
        { op: "rotateWorkerLog", path: log, nowMs: start + 17 * DAY, maxBytes: 1000, maxAgeDays: 1 },
        { op: "readText", path: log },
      ];
    },
  },
];


const v1PullRequest = (number, repository, createdAt) => ({
  id: `${repository}-${number}`, number, repository, title: "t", body: "", author: "neco",
  draft: false, labels: [], assignees: [], reviewers: [], headRef: `feat/${number}`, baseRef: "main",
  headSha: "a".repeat(40), baseSha: "b".repeat(40), status: "open", checkStatus: "queued", mergeCommitSha: null,
  createdAt, updatedAt: createdAt,
});

const legacyCases = [
  {
    name: "a version 1 state file is imported, renumbered by creation and archived",
    database: (directory) => join(directory, "state.json"),
    steps: (_path, directory) => {
      const state = join(directory, "state.json");
      return [
        { op: "clock", name: "clock", start: Date.parse("2031-08-03T00:00:00.000Z"), step: 1_000 },
        { op: "writeText", path: state, text: JSON.stringify({
          version: 1,
          repositories: [{ repository: "LUDIARS/Revisor", rootPath: "C:/work/Revisor", baseRef: "main", testCases: [] }],
          pullRequests: [
            v1PullRequest(1, "LUDIARS/Revisor", "2031-08-01T00:00:00.000Z"),
            v1PullRequest(1, "LUDIARS/Concordia", "2031-08-01T01:00:00.000Z"),
            v1PullRequest(2, "LUDIARS/Revisor", "2031-08-01T02:00:00.000Z"),
          ],
        }) },
        store("a", "pr", "pr", { path: state }),
        call("a", "listPullRequests"),
        call("a", "listRepositories"),
        call("a", "createPullRequest", pullRequestInput({ repository: "LUDIARS/Revisor", headSha: "c".repeat(40) })),
        { op: "readText", path: `${state}.migrated` },
        store("b", "pr", "pr", { path: state }),
        call("b", "listPullRequests"),
      ];
    },
  },
  {
    name: "a separately stored legacy state and queue are imported without replacing a prior archive",
    steps: (path, directory) => {
      const legacyState = join(directory, "revisor.state.json");
      const legacyJobs = join(directory, "revisor.jobs.json");
      return [
        { op: "clock", name: "clock", start: Date.parse("2031-08-03T00:00:00.000Z"), step: 1_000 },
        { op: "writeText", path: legacyState, text: JSON.stringify({
          version: 2, nextPullRequestNumber: 4, repositories: [],
          pullRequests: [{ ...v1PullRequest(3, "LUDIARS/Product", "2031-08-01T00:00:00.000Z"), id: "kept-id" }],
        }) },
        { op: "writeText", path: `${legacyState}.migrated`, text: "older backup" },
        { op: "writeText", path: legacyJobs, text: JSON.stringify({ version: 1, jobs: [{
          id: "legacy", key: "LUDIARS/Product#1@aaa", localPrId: "pr-legacy",
          request: jobRequest({ localPrId: "pr-legacy" }), status: "queued", attempts: 0, claimedPid: null,
          error: null, createdAt: "2031-08-01T00:00:00.000Z", updatedAt: "2031-08-01T00:00:00.000Z",
        }] }) },
        { op: "writeText", path: `${legacyJobs}.migrated`, text: "older backup" },
        store("a", "pr", "pr", { legacyPath: legacyState }),
        call("a", "listPullRequests"),
        call("a", "createPullRequest", pullRequestInput()),
        store("jobs", "jobs", "job", { legacyPath: legacyJobs }),
        call("jobs", "list"),
        call("jobs", "claimNext"),
        { op: "readText", path: `${legacyState}.migrated` },
        { op: "readText", path: `${legacyState}.migrated.1` },
        { op: "readText", path: `${legacyJobs}.migrated` },
        { op: "readText", path: `${legacyJobs}.migrated.1` },
      ];
    },
  },
  {
    name: "an empty state file is a fresh database and a broken one is refused",
    database: (directory) => join(directory, "empty.json"),
    steps: (_path, directory) => [
      { op: "writeText", path: join(directory, "empty.json"), text: "" },
      open("empty", "pr", { path: join(directory, "empty.json") }),
      call("empty", "listPullRequests"),
      { op: "readText", path: join(directory, "empty.json.migrated") },
      { op: "writeText", path: join(directory, "broken.json"), text: "{ this is not json" },
      open("broken", "pr", { path: join(directory, "broken.json") }),
      call("broken", "listPullRequests"),
      { op: "writeText", path: join(directory, "blank.json"), text: " \n" },
      open("blank", "pr", { path: join(directory, "blank.json") }),
      call("blank", "listPullRequests"),
      { op: "readText", path: join(directory, "blank.json.migrated") },
    ],
  },
];

const cases = [...dbCases, ...retentionCases, ...legacyCases].filter((testCase) => testCase.name.includes(only));
let failures = 0;
for (const testCase of cases) {
  const reference = await runCase(testCase, "node");
  for (const mode of MODES.slice(1)) {
    const actual = await runCase(testCase, mode);
    const difference = firstDifference(reference, actual);
    if (difference) {
      failures += 1;
      console.log(`FAIL [${mode}] ${testCase.name}`);
      console.log(`  at ${difference.where}`);
      console.log(`  node:   ${JSON.stringify(difference.left)?.slice(0, 2000)}`);
      console.log(`  ${mode}: ${JSON.stringify(difference.right)?.slice(0, 2000)}`);
    }
  }
  if (show) console.log(`done ${testCase.name}`);
}
console.log(`${cases.length} cases x ${MODES.length - 1} modes against node: ${failures} differences`);
process.exitCode = failures ? 1 : 0;
