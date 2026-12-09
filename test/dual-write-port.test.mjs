import assert from "node:assert/strict";
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { SQLITE_TARGET } from "../src/db-target.mjs";
import { RevisorDbError } from "../src/db-error.mjs";
import { createDualWritePort } from "../src/dual-write/dual-write-port.mjs";
import { DUAL_WRITE_DRIFT_KEY, readDualWriteDrift } from "../src/dual-write/dual-write-drift.mjs";
import { getMeta, openRevisorDb, setMeta, takeCounter, unmirrored } from "../src/revisor-db.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

// 二重書きの口 (spec/feature/state-db-dual-write.md)。 正本は本物の SQLite、影は偽の口を注入する
// (影の失敗・遅れ・開けない状態を作るため)。 本物の Postgres を影にするのは
// test/db/dual-write-postgres.test.mjs (npm run test:db)。

/** 偽の影。 commit したトランザクションの文だけを `committed` に残す。 */
function fakeShadow({ kind = "postgres", fail = null, hang = false } = {}) {
  const shadow = {
    kind,
    committed: [],
    rolledBack: 0,
    modes: [],
    closed: false,
    fail,
    hang,
    async transaction(run, { mode }) {
      shadow.modes.push(mode);
      const statements = [];
      const tx = {
        kind,
        mode,
        async query(sql, params = []) {
          statements.push({ via: "query", sql, params });
          return [];
        },
        async exec(sql, params = []) {
          if (shadow.hang) await new Promise((resolve) => setTimeout(resolve, 200));
          if (shadow.fail) throw shadow.fail;
          statements.push({ via: "exec", sql, params });
          return { changes: 1 };
        },
      };
      try {
        await run(tx);
      } catch (error) {
        shadow.rolledBack += 1;
        throw error;
      }
      shadow.committed.push(...statements);
    },
    async close() {
      shadow.closed = true;
    },
  };
  return shadow;
}

async function openPrimary(t) {
  const directory = mkdtempSync(join(tmpdir(), "revisor-dual-port-"));
  const db = await openRevisorDb(join(directory, "revisor.db"), { database: SQLITE_TARGET });
  t.after(async () => {
    await db.close().catch(() => {});
    removeFixture(directory);
  });
  return db;
}

function manualClock(start = Date.parse("2026-12-09T00:00:00.000Z")) {
  let value = start;
  const clock = () => value;
  clock.advance = (ms) => {
    value += ms;
  };
  return clock;
}

test("writes are copied to the shadow in the order they reached the primary", async (t) => {
  const primary = await openPrimary(t);
  const shadow = fakeShadow();
  const db = createDualWritePort(primary, () => shadow, { log: () => {} });
  await db.transaction(async (tx) => {
    assert.equal(tx.kind, "sqlite");
    await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["a", "1"]);
    await tx.query("SELECT value FROM meta WHERE key = ?", ["a"]);
    await tx.exec("UPDATE meta SET value = ? WHERE key = ?", ["2", "a"]);
  });
  await db.exec("DELETE FROM meta WHERE key = ?", ["a"]);
  assert.deepEqual(shadow.committed.map(({ via, sql, params }) => [via, sql, params]), [
    ["exec", "INSERT INTO meta (key, value) VALUES (?, ?)", ["a", "1"]],
    ["exec", "UPDATE meta SET value = ? WHERE key = ?", ["2", "a"]],
    ["exec", "DELETE FROM meta WHERE key = ?", ["a"]],
  ], "reads are not copied; deletes are");
  assert.deepEqual(shadow.modes, ["write", "rows"], "the shadow transaction uses the primary's mode");
  assert.equal(await getMeta(primary, "a"), null);
});

test("reads and rolled-back transactions never reach the shadow", async (t) => {
  const primary = await openPrimary(t);
  const shadow = fakeShadow();
  const db = createDualWritePort(primary, () => shadow, { log: () => {} });
  await db.query("SELECT 1 AS one");
  await db.transaction(async (tx) => tx.query("SELECT 1 AS one"), { mode: "read" });
  await db.transaction(async () => {});
  await assert.rejects(db.transaction(async (tx) => {
    await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["b", "1"]);
    throw new Error("boom");
  }), /boom/);
  assert.deepEqual(shadow.committed, []);
  assert.deepEqual(shadow.modes, [], "a transaction without writes does not open the shadow transaction");
  assert.equal(await getMeta(primary, "b"), null);
});

test("the primary hands out the numbers and the shadow receives the next value", async (t) => {
  const primary = await openPrimary(t);
  const shadow = fakeShadow({ kind: "postgres" });
  const db = createDualWritePort(primary, () => shadow, { log: () => {} });
  const taken = [];
  for (let index = 0; index < 3; index += 1) {
    taken.push(await db.transaction((tx) => takeCounter(tx, "nextPullRequestNumber")));
  }
  assert.deepEqual(taken, [1, 2, 3]);
  assert.equal(await getMeta(primary, "nextPullRequestNumber"), "4");
  assert.deepEqual(shadow.committed.map(({ via, sql, params }) => [via, sql, params]), [
    ["query", "SELECT setval('revisor_pull_request_number_seq', ?, false)", [2]],
    ["query", "SELECT setval('revisor_pull_request_number_seq', ?, false)", [3]],
    ["query", "SELECT setval('revisor_pull_request_number_seq', ?, false)", [4]],
  ], "the primary's meta write for the counter is not copied as SQL");

  const sqliteShadow = fakeShadow({ kind: "sqlite" });
  const second = createDualWritePort(primary, () => sqliteShadow, { log: () => {} });
  assert.equal(await second.transaction((tx) => takeCounter(tx, "nextFastLaneSequence")), 1);
  assert.deepEqual(sqliteShadow.committed.map(({ params }) => params), [["nextFastLaneSequence", "2"]]);
});

test("a failed shadow write keeps the primary write, records the miss and pauses copying", async (t) => {
  const primary = await openPrimary(t);
  const shadow = fakeShadow({ fail: new RevisorDbError({ backend: "postgres", code: "08006" }) });
  const clock = manualClock();
  const lines = [];
  let opened = 0;
  const db = createDualWritePort(primary, () => {
    opened += 1;
    return shadow;
  }, { clock, cooldownMs: 1_000, log: (line) => lines.push(line) });

  await db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["kept", "1"]);
  assert.equal(await getMeta(primary, "kept"), "1", "the primary is preferred");
  assert.equal(shadow.rolledBack, 1);
  let drift = await readDualWriteDrift(primary);
  assert.equal(drift.count, 1);
  assert.equal(drift.lastReason, "db_error:08006");
  assert.equal(lines.length, 1);
  assert.match(lines[0], /db_error:08006/);
  assert.equal(lines[0].includes("kept"), false, "the log has no values");
  assert.equal(shadow.closed, true, "the failed shadow is closed and reopened later");

  // cooldown の間は影を開かずに記録だけする。
  await db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["skipped", "1"]);
  drift = await readDualWriteDrift(primary);
  assert.equal(drift.count, 2);
  assert.equal(drift.lastReason, "shadow_suspended");
  assert.equal(opened, 1);

  // cooldown の後は開き直して写す。
  clock.advance(1_001);
  shadow.fail = null;
  await db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["copied", "1"]);
  assert.equal(opened, 2);
  assert.deepEqual(shadow.committed.map(({ params }) => params), [["copied", "1"]]);
  assert.equal((await readDualWriteDrift(primary)).count, 2);
  assert.equal(await getMeta(primary, DUAL_WRITE_DRIFT_KEY) !== null, true);
});

test("a shadow that does not answer within the budget is abandoned, not committed", async (t) => {
  const primary = await openPrimary(t);
  const shadow = fakeShadow({ hang: true });
  const db = createDualWritePort(primary, () => shadow, { budgetMs: 20, log: () => {} });
  await db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["slow", "1"]);
  assert.equal(await getMeta(primary, "slow"), "1");
  assert.equal((await readDualWriteDrift(primary)).lastReason, "shadow_timeout");
  await new Promise((resolve) => setTimeout(resolve, 300));
  assert.deepEqual(shadow.committed, [], "the abandoned shadow transaction rolls back when its statement returns");
  assert.equal(shadow.rolledBack, 1);
});

test("a shadow that cannot be opened does not stop the primary", async (t) => {
  const primary = await openPrimary(t);
  const clock = manualClock();
  let attempts = 0;
  const shadow = fakeShadow();
  const db = createDualWritePort(primary, async () => {
    attempts += 1;
    if (attempts === 1) throw Object.assign(new Error("connect failed with private detail"), { code: "ECONNREFUSED" });
    return shadow;
  }, { clock, cooldownMs: 10, log: () => {} });
  await db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["first", "1"]);
  const drift = await readDualWriteDrift(primary);
  assert.equal(drift.count, 1);
  assert.equal(drift.lastReason, "error:Error:ECONNREFUSED", "only the name and code are kept");
  clock.advance(11);
  await db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["second", "1"]);
  assert.deepEqual(shadow.committed.map(({ params }) => params), [["second", "1"]]);
});

test("the unmirrored port applies primary-only setup without copying it", async (t) => {
  const primary = await openPrimary(t);
  const shadow = fakeShadow();
  const db = createDualWritePort(primary, () => shadow, { log: () => {} });
  assert.equal(unmirrored(db), primary);
  assert.equal(unmirrored(primary), primary);
  await setMeta(unmirrored(db), "setup", "1");
  assert.deepEqual(shadow.committed, []);
  await db.close();
  assert.equal(shadow.closed, false, "a shadow that was never opened is not touched");
});

test("closing closes both sides", async (t) => {
  const primary = await openPrimary(t);
  const shadow = fakeShadow();
  const db = createDualWritePort(primary, () => shadow, { log: () => {} });
  await db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["c", "1"]);
  await db.close();
  assert.equal(shadow.closed, true);
  await assert.rejects(primary.query("SELECT 1 AS one"), /closed/);
});
