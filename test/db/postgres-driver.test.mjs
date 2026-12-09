// Postgres の driver: エラーの口 (DETAIL・値・SQL・パラメータを落とす)、書き込みの直列化、
// 読むトランザクションのスナップショット、トランザクションの上限、DB の境界。
// テスト用のクラスタの TEST_DATABASE_URL が要る。 無ければ skip せずに失敗する。
import assert from "node:assert/strict";
import test from "node:test";
import { inspect } from "node:util";
import { DB_ROLES, DbBoundaryError, declareProcessDbRole, resetProcessDbRole } from "../../src/db-access-boundary.mjs";
import { RevisorDbError } from "../../src/db-error.mjs";
import { PostgresTarget } from "../../src/db-target.mjs";
import { TransactionLimitError } from "../../src/db-transaction-handle.mjs";
import { openPostgresRevisorDb } from "../../src/postgres/postgres-revisor-db.mjs";
import { openRevisorDb } from "../../src/revisor-db.mjs";
import { cleanupScope, postgresDatabase } from "../helpers/revisor-db-backend.mjs";

const SENTINEL = "sentinel-value-that-must-not-leak";

async function migrated(t, options = {}) {
  const scope = cleanupScope(t);
  const database = await postgresDatabase(scope);
  const db = scope.track(await openPostgresRevisorDb(database.url, options));
  return { scope, url: database.url, db };
}

function assertRedacted(error, { code, table = null, constraint = null }) {
  assert.ok(error instanceof RevisorDbError, `expected RevisorDbError, got ${error?.name}`);
  assert.equal(error.code, code);
  assert.equal(error.table, table);
  assert.equal(error.constraint, constraint);
  assert.equal(error.cause, undefined, "the driver error is not kept as a cause");
  for (const field of ["detail", "where", "hint", "query", "parameters", "routine", "position"]) {
    assert.equal(error[field], undefined, `${field} is dropped`);
  }
  const shown = [error.message, error.stack, inspect(error, { depth: 5, showHidden: true }), JSON.stringify(error)].join("\n");
  assert.equal(shown.includes(SENTINEL), false, "no value from the statement reaches the error");
  assert.equal(shown.includes("INSERT INTO"), false, "the statement text is not in the error");
  return true;
}

test("a unique violation keeps only the code, table and constraint", async (t) => {
  const { db } = await migrated(t);
  await db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", [SENTINEL, "1"]);
  await assert.rejects(
    db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", [SENTINEL, "2"]),
    (error) => assertRedacted(error, { code: "23505", table: "meta", constraint: "meta_pkey" }),
  );
  await assert.rejects(
    db.transaction((tx) => tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", [SENTINEL, "3"])),
    (error) => assertRedacted(error, { code: "23505", table: "meta", constraint: "meta_pkey" }),
  );
});

test("an invalid value does not quote the value back", async (t) => {
  const { db } = await migrated(t);
  await assert.rejects(
    db.query("SELECT CAST(? AS integer) AS value", [SENTINEL]),
    (error) => assertRedacted(error, { code: "22P02" }),
  );
  await assert.rejects(
    db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", [SENTINEL, null]),
    (error) => assertRedacted(error, { code: "23502", table: "meta" }),
  );
});

test("a wrong password fails with the code only, without the URL or the role", async (t) => {
  const scope = cleanupScope(t);
  const database = await postgresDatabase(scope);
  const url = new URL(database.url);
  url.password = SENTINEL;
  await assert.rejects(openPostgresRevisorDb(url.toString()), (error) => {
    assert.ok(error instanceof RevisorDbError);
    assert.equal(error.code, "28P01");
    const shown = [error.message, error.stack, inspect(error, { showHidden: true })].join("\n");
    assert.equal(shown.includes(SENTINEL), false);
    assert.equal(shown.includes("ludiars_test"), false);
    return true;
  });
});

test("write transactions run one at a time, like SQLite's BEGIN IMMEDIATE", async (t) => {
  const { scope, url, db } = await migrated(t);
  const other = scope.track(await openPostgresRevisorDb(url));
  const order = [];
  let releaseFirst;
  const firstHolds = new Promise((resolve) => {
    releaseFirst = resolve;
  });
  let firstStarted;
  const started = new Promise((resolve) => {
    firstStarted = resolve;
  });
  const first = db.transaction(async (tx) => {
    order.push("first:start");
    await tx.query("SELECT 1 AS one");
    firstStarted();
    await firstHolds;
    await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["serial", "first"]);
    order.push("first:end");
  });
  await started;
  const second = other.transaction(async (tx) => {
    order.push("second:start");
    const row = (await tx.query("SELECT value FROM meta WHERE key = ?", ["serial"]))[0];
    order.push(`second:saw:${row?.value ?? "nothing"}`);
  });
  await new Promise((resolve) => setTimeout(resolve, 300));
  assert.deepEqual(order, ["first:start"], "the second writer waits for the first to commit");
  releaseFirst();
  await Promise.all([first, second]);
  assert.deepEqual(order, ["first:start", "first:end", "second:start", "second:saw:first"]);
});

test("a read transaction sees one snapshot and is not blocked by writers", async (t) => {
  const { scope, url, db } = await migrated(t);
  const writer = scope.track(await openPostgresRevisorDb(url));
  const seen = await db.transaction(async (tx) => {
    const before = (await tx.query("SELECT count(*) AS count FROM meta"))[0].count;
    await writer.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["snapshot", "1"]);
    const after = (await tx.query("SELECT count(*) AS count FROM meta"))[0].count;
    return { before, after };
  }, { mode: "read" });
  assert.equal(seen.after, seen.before, "the snapshot does not move inside the transaction");
  assert.equal((await db.query("SELECT value FROM meta WHERE key = ?", ["snapshot"]))[0].value, "1");
  await assert.rejects(
    db.transaction((tx) => tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["ro", "1"]), { mode: "read" }),
    { name: "RevisorDbError", code: "25006" },
  );
});

test("the transaction limits roll back on Postgres too", async (t) => {
  let now = 0;
  const { db } = await migrated(t, { clock: () => now, limits: { maxIdleMs: 50 } });
  await assert.rejects(db.transaction(async (tx) => {
    await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["limited", "1"]);
    now += 100;
    await tx.query("SELECT 1 AS one");
  }), TransactionLimitError);
  assert.deepEqual(await db.query("SELECT value FROM meta WHERE key = ?", ["limited"]), []);
});

test("each row change bumps the PR list revision in the same transaction", async (t) => {
  const { db } = await migrated(t);
  const revision = async () => Number((await db.query("SELECT value FROM meta WHERE key = 'pr_list_revision'"))[0].value);
  const start = await revision();
  await db.transaction(async (tx) => {
    await tx.exec("INSERT INTO pull_requests (id, record) VALUES (?, ?), (?, ?)", ["a", "{}", "b", "{}"]);
    await tx.exec("INSERT INTO jobs (id, record) VALUES (?, ?)", ["job", "{}"]);
  });
  assert.equal(await revision(), start + 2);
  await assert.rejects(db.transaction(async (tx) => {
    await tx.exec("DELETE FROM pull_requests WHERE id = ?", ["a"]);
    throw new Error("rolled back");
  }), /rolled back/);
  assert.equal(await revision(), start + 2, "a rolled back change does not move the revision");
});

test("a client process is refused before any connection is made", async (t) => {
  declareProcessDbRole(DB_ROLES.CLIENT);
  t.after(resetProcessDbRole);
  // 誰も受けていないポート。 境界で断られるなら接続は試みられない。
  const target = new PostgresTarget(`postgres://ludiars_test:${SENTINEL}@127.0.0.1:9/postgres`);
  await assert.rejects(openRevisorDb("unused", { database: target }), DbBoundaryError);
});
