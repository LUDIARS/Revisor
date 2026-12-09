import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { existsSync, mkdtempSync } from "node:fs";
import { createServer } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import test from "node:test";
import {
  DB_ROLES,
  DbBoundaryError,
  dbRoleForCommand,
  declareProcessDbRole,
  processDbRole,
  resetProcessDbRole,
  withoutDbRole,
  workerSpawnEnvironment,
} from "../src/db-access-boundary.mjs";
import { JobStore } from "../src/job-store.mjs";
import { PushHandoffStore } from "../src/push-handoff-store.mjs";
import { openRevisorDb } from "../src/revisor-db.mjs";
import { LocalPrStore } from "../src/state-store.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

const CLI = fileURLToPath(new URL("../src/cli.mjs", import.meta.url));

function fixture() {
  const directory = mkdtempSync(join(tmpdir(), "revisor-db-boundary-"));
  return { directory, dbPath: join(directory, "revisor.db") };
}

async function closedPort() {
  const server = createServer();
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const { port } = server.address();
  await new Promise((resolve) => server.close(resolve));
  return port;
}

test("decides the role from the command: only serve owns the DB and run-worker needs the server's mark", () => {
  assert.equal(dbRoleForCommand(["serve"], {}), DB_ROLES.SERVER);
  assert.equal(dbRoleForCommand(["ui"], {}), DB_ROLES.SERVER);
  assert.equal(dbRoleForCommand(["run-worker"], { REVISOR_DB_ROLE: "worker" }), DB_ROLES.WORKER);
  for (const args of [["pr", "list"], ["guard-push", "--repo", "x"], ["push"], ["queue", "status"], ["serve", "--x"]]) {
    assert.equal(dbRoleForCommand(args, { REVISOR_DB_ROLE: "worker" }), DB_ROLES.CLIENT, args.join(" "));
  }
  assert.throws(() => dbRoleForCommand(["run-worker"], {}), DbBoundaryError);
  assert.throws(() => dbRoleForCommand(["run-worker"], { REVISOR_DB_ROLE: "server" }), /サーバが起動します/);
});

test("a client process cannot open the state DB, the job queue or the handoff ledger", async (t) => {
  const { directory, dbPath } = fixture();
  t.after(() => {
    resetProcessDbRole();
    removeFixture(directory);
  });
  declareProcessDbRole(DB_ROLES.CLIENT);
  assert.equal(processDbRole(), DB_ROLES.CLIENT);
  await assert.rejects(async () => openRevisorDb(dbPath), DbBoundaryError);
  await assert.rejects(new LocalPrStore({ path: dbPath }).listRepositories(), DbBoundaryError);
  await assert.rejects(new JobStore({ path: dbPath }).state(), DbBoundaryError);
  await assert.rejects(PushHandoffStore.open(dbPath), DbBoundaryError);
  assert.equal(existsSync(dbPath), false, "the refused open must not create the database");
});

test("the server and its workers open the state DB as before", async (t) => {
  const { directory, dbPath } = fixture();
  t.after(() => {
    resetProcessDbRole();
    removeFixture(directory);
  });
  for (const role of [DB_ROLES.SERVER, DB_ROLES.WORKER]) {
    declareProcessDbRole(role);
    const store = new LocalPrStore({ path: dbPath });
    try {
      assert.deepEqual(await store.listRepositories(), []);
    } finally {
      await store.close();
    }
  }
  assert.throws(() => declareProcessDbRole("admin"), TypeError);
});

test("the worker mark is added for the spawned worker and removed for code under review", () => {
  const env = { PATH: "x" };
  assert.deepEqual(workerSpawnEnvironment(env), { PATH: "x", REVISOR_DB_ROLE: "worker" });
  assert.deepEqual(env, { PATH: "x" });
  assert.deepEqual(withoutDbRole({ PATH: "x", REVISOR_DB_ROLE: "worker", Revisor_Db_Role: "worker" }), { PATH: "x" });
});

function runCli(args, env) {
  return spawnSync(process.execPath, [CLI, ...args], {
    encoding: "utf8",
    windowsHide: true,
    timeout: 60_000,
    env: { ...process.env, ...env },
  });
}

test("the CLI asks the server instead of opening the DB, and says so when the server is down", async (t) => {
  const { directory, dbPath } = fixture();
  t.after(() => removeFixture(directory));
  const { REVISOR_DB_ROLE: _ignored, ...inherited } = process.env;
  const result = spawnSync(process.execPath, [CLI, "pr", "list"], {
    encoding: "utf8",
    windowsHide: true,
    timeout: 60_000,
    env: {
      ...inherited,
      REVISOR_DB_PATH: dbPath,
      REVISOR_CONFIG_PATH: join(directory, "config.json"),
      REVISOR_PORT: String(await closedPort()),
    },
  });
  assert.equal(result.status, 1, result.stderr);
  assert.match(result.stderr, /Revisor サーバ \(http:\/\/127\.0\.0\.1:\d+\) に届きません/);
  assert.equal(existsSync(dbPath), false, "the CLI must not create or open the state DB");
});

test("a hand-started run-worker is refused before it opens the DB", async (t) => {
  const { directory, dbPath } = fixture();
  t.after(() => removeFixture(directory));
  const result = runCli(["run-worker"], {
    REVISOR_DB_ROLE: "",
    REVISOR_DB_PATH: dbPath,
    REVISOR_CONFIG_PATH: join(directory, "config.json"),
  });
  assert.equal(result.status, 1, result.stderr);
  assert.match(result.stderr, /revisor run-worker は Revisor サーバが起動します/);
  assert.equal(existsSync(dbPath), false);
});
