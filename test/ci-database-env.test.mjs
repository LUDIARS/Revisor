import assert from "node:assert/strict";
import { mkdirSync, mkdtempSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { augurBusPlanner } from "../src/augur-test-buses.mjs";
import { runPlannedTests, runRegisteredTests } from "../src/ci.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

const PRODUCTION = "postgres://revisor_app:prod@127.0.0.1:5433/revisor";
const TEST_DB = "postgres://ludiars_test:test@127.0.0.1:5434/postgres";
const TEST_KVS = "redis://ludiars_test:test@127.0.0.1:6382";
const WORKER_ENV = Object.freeze({
  PATH: "x",
  REVISOR_DB_ROLE: "worker",
  REVISOR_DATABASE_URL: PRODUCTION,
  TEST_DATABASE_URL: TEST_DB,
  TEST_KVS_URL: TEST_KVS,
});

function recordingExecute(calls, stdout = "") {
  return async (options) => {
    calls.push(options);
    return { ok: true, exitCode: 0, stdout, stderr: "" };
  };
}

test("only a registered case marked database gets the test URLs; none gets the production URL", async () => {
  const calls = [];
  await runRegisteredTests({
    worktreePath: process.cwd(),
    platform: "linux",
    env: WORKER_ENV,
    testCases: [
      { name: "unit", command: "npm", args: ["test"], cwd: ".", timeoutMs: 1 },
      { name: "db", command: "npm", args: ["run", "test:db"], cwd: ".", timeoutMs: 1, database: true },
    ],
    execute: recordingExecute(calls),
  });
  const [unit, db] = calls.map((call) => call.env);
  assert.deepEqual(unit, { PATH: "x" });
  assert.deepEqual(db, { PATH: "x", TEST_DATABASE_URL: TEST_DB, TEST_KVS_URL: TEST_KVS });
});

test("the planned route keeps the test URLs for database cases after stripping the env", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-ci-db-env-"));
  try {
    const calls = [];
    await runPlannedTests({
      worktreePath: directory,
      env: WORKER_ENV,
      testCases: [
        { name: "test", command: "npm", args: ["test"], cwd: ".", timeoutMs: 1 },
        { name: "test-db", command: "npm", args: ["run", "test:db"], cwd: ".", timeoutMs: 1, database: true },
      ],
      plan: { testSelection: { selected: ["test", "test-db"], skipped: [] } },
      execute: recordingExecute(calls),
    });
    const byName = Object.fromEntries(calls.map((call) => [call.args.at(-1), call.env]));
    assert.equal(Object.values(byName).some((env) => Object.hasOwn(env, "REVISOR_DATABASE_URL")), false);
    assert.equal(Object.hasOwn(byName.test, "TEST_DATABASE_URL"), false);
    assert.equal(byName["test:db"].TEST_DATABASE_URL, TEST_DB);
  } finally {
    removeFixture(directory);
  }
});

function augurCheckout({ buses, records }) {
  const directory = mkdtempSync(join(tmpdir(), "revisor-augur-bus-"));
  mkdirSync(join(directory, ".augur"));
  writeFileSync(join(directory, ".augur", "tests.config.json"), JSON.stringify({ version: 1, repository: "X", buses }));
  writeFileSync(join(directory, ".augur", "tests.jsonl"), `${records.map((record) => JSON.stringify(record)).join("\n")}\n`);
  const augurFolder = join(directory, "augur");
  mkdirSync(join(augurFolder, "bin"), { recursive: true });
  writeFileSync(join(augurFolder, "bin", "augur.mjs"), "");
  return { directory, augurFolder };
}

function record(id, domain, { tags, status = "active" } = {}) {
  return { id, status, domains: { business: [], program: [domain] }, ...(tags ? { tags } : {}) };
}

const DB_BUSES = { local: { type: "local", env: [] }, db: { type: "local", env: ["TEST_DATABASE_URL", "TEST_KVS_URL"] } };

test("a domain without bus-tagged tests keeps the single domain bundle", () => {
  const { directory } = augurCheckout({ buses: DB_BUSES, records: [record("t-1", "queue")] });
  try {
    assert.deepEqual(augurBusPlanner(directory)("queue"), [{ bundle: "domain:queue", bus: null, database: false }]);
  } finally {
    removeFixture(directory);
  }
});

test("bus-tagged tests run on their bus and only a bus listing the test URLs gets them", async () => {
  const { directory, augurFolder } = augurCheckout({
    buses: DB_BUSES,
    records: [
      record("t-plain", "queue"),
      record("t-db-b", "queue", { tags: ["bus:db"] }),
      record("t-db-a", "queue", { tags: ["bus:db"] }),
      record("t-retired", "queue", { tags: ["bus:db"], status: "retired" }),
      record("t-other", "ui", { tags: ["bus:db"] }),
    ],
  });
  try {
    assert.deepEqual(augurBusPlanner(directory)("queue"), [
      { bundle: "ids:t-plain", bus: null, database: false },
      { bundle: "ids:t-db-a,t-db-b", bus: "db", database: true },
    ]);
    const calls = [];
    const run = { runId: "r-1", summary: { total: 1, passed: 1, failed: 0 }, status: "passed" };
    const results = await runPlannedTests({
      worktreePath: directory,
      env: WORKER_ENV,
      testCases: [{ name: "install", command: "npm", args: ["ci"], cwd: ".", timeoutMs: 1 }],
      plan: { testSelection: { selected: [], skipped: [] } },
      targetDomains: ["queue"],
      augurFolder,
      execute: recordingExecute(calls, JSON.stringify(run)),
    });
    const augurCalls = calls.filter((call) => call.args.includes("--for-revisor"));
    assert.equal(augurCalls.length, 2);
    const plain = augurCalls.find((call) => call.args.includes("ids:t-plain"));
    const db = augurCalls.find((call) => call.args.includes("ids:t-db-a,t-db-b"));
    assert.equal(plain.args.includes("--bus"), false);
    assert.equal(Object.hasOwn(plain.env, "TEST_DATABASE_URL"), false);
    assert.deepEqual(db.args.slice(db.args.indexOf("--bus"), db.args.indexOf("--bus") + 2), ["--bus", "db"]);
    assert.equal(db.env.TEST_DATABASE_URL, TEST_DB);
    assert.equal(db.env.TEST_KVS_URL, TEST_KVS);
    for (const call of calls) assert.equal(Object.hasOwn(call.env, "REVISOR_DATABASE_URL"), false);
    assert.deepEqual(results.filter((item) => item.domain).map((item) => item.name).sort(),
      ["動作ブロック (queue / db)", "動作ブロック (queue)"]);
  } finally {
    removeFixture(directory);
  }
});

test("a tagged bus that does not list the test URLs gets no URL", () => {
  const { directory } = augurCheckout({
    buses: { local: { type: "local", env: [] }, slow: { type: "local", env: ["SLOW"] } },
    records: [record("t-slow", "queue", { tags: ["bus:slow"] })],
  });
  try {
    assert.deepEqual(augurBusPlanner(directory)("queue"), [{ bundle: "ids:t-slow", bus: "slow", database: false }]);
  } finally {
    removeFixture(directory);
  }
});
