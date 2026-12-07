import assert from "node:assert/strict";
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { createDbPort, DbPortMisuseError, queryOne } from "../src/db-port.mjs";
import { TransactionClosedError, TransactionLimitError } from "../src/db-transaction-handle.mjs";
import { openSqliteRevisorDb } from "../src/sqlite-revisor-db.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

function temporaryDatabase(t, options = {}) {
  const directory = mkdtempSync(join(tmpdir(), "revisor-db-port-"));
  const path = join(directory, "revisor.db");
  const opened = [];
  t.after(async () => {
    for (const db of opened) await db.close();
    removeFixture(directory);
  });
  return {
    path,
    async open(extra = {}) {
      const db = await openSqliteRevisorDb(path, { ...options, ...extra });
      opened.push(db);
      return db;
    },
  };
}

/** テストで進める時計。 */
function manualClock() {
  let now = 1_000;
  const clock = () => now;
  clock.advance = (ms) => {
    now += ms;
  };
  return clock;
}

async function metaValue(db, key) {
  return (await queryOne(db, "SELECT value FROM meta WHERE key = ?", [key]))?.value ?? null;
}

test("commits a transaction and returns the callback result", async (t) => {
  const db = await temporaryDatabase(t).open();
  assert.equal(db.kind, "sqlite");
  const result = await db.transaction(async (tx) => {
    const { changes } = await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["a", "1"]);
    assert.equal(changes, 1);
    return (await tx.query("SELECT value FROM meta WHERE key = ?", ["a"]))[0].value;
  });
  assert.equal(result, "1");
  assert.equal(await metaValue(db, "a"), "1");
});

test("rolls back and rethrows when the callback fails", async (t) => {
  const db = await temporaryDatabase(t).open();
  await assert.rejects(
    db.transaction(async (tx) => {
      await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["b", "1"]);
      throw new Error("boom");
    }),
    /boom/,
  );
  assert.equal(await metaValue(db, "b"), null);
  // 失敗の後も次のトランザクションは通る。
  await db.transaction((tx) => tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["b", "2"]));
  assert.equal(await metaValue(db, "b"), "2");
});

test("rejects a transaction that runs past the duration limit and rolls it back", async (t) => {
  const clock = manualClock();
  const db = await temporaryDatabase(t, { clock, limits: { maxDurationMs: 100, maxIdleMs: 1_000_000 } }).open();
  await assert.rejects(
    db.transaction(async (tx) => {
      await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["c", "1"]);
      clock.advance(101);
    }),
    (error) => error instanceof TransactionLimitError && error.reason === "duration",
  );
  assert.equal(await metaValue(db, "c"), null);
});

test("rejects a transaction that waits too long between operations", async (t) => {
  const clock = manualClock();
  const db = await temporaryDatabase(t, { clock, limits: { maxDurationMs: 1_000_000, maxIdleMs: 50 } }).open();
  await assert.rejects(
    db.transaction(async (tx) => {
      await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["d", "1"]);
      clock.advance(51);
      await tx.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["d2", "1"]);
    }),
    (error) => error instanceof TransactionLimitError && error.reason === "idle",
  );
  assert.equal(await metaValue(db, "d"), null);
  assert.equal(await metaValue(db, "d2"), null);
});

test("refuses the outer port and nested transactions inside a transaction", async (t) => {
  const db = await temporaryDatabase(t).open();
  await assert.rejects(
    db.transaction(() => db.query("SELECT 1")),
    DbPortMisuseError,
  );
  await assert.rejects(
    db.transaction(() => db.transaction(() => undefined)),
    DbPortMisuseError,
  );
});

test("refuses another port on the same file inside a transaction", async (t) => {
  const fixture = temporaryDatabase(t);
  const first = await fixture.open();
  const second = await fixture.open();
  await assert.rejects(
    first.transaction(() => second.query("SELECT 1")),
    DbPortMisuseError,
  );
});

test("refuses a transaction handle after the transaction ended", async (t) => {
  const db = await temporaryDatabase(t).open();
  let leaked;
  await db.transaction((tx) => {
    leaked = tx;
  });
  await assert.rejects(leaked.query("SELECT 1"), TransactionClosedError);
});

test("serialises write transactions of two ports on the same file in one process", async (t) => {
  const fixture = temporaryDatabase(t);
  const first = await fixture.open();
  const second = await fixture.open();
  await first.exec("INSERT INTO meta (key, value) VALUES ('counter', '0')");
  const increment = (db) => db.transaction(async (tx) => {
    const [{ value }] = await tx.query("SELECT value FROM meta WHERE key = 'counter'");
    // await で他の口へ番を譲っても、 割り込まれない。
    await new Promise((resolve) => setImmediate(resolve));
    await tx.exec("UPDATE meta SET value = ? WHERE key = 'counter'", [String(Number(value) + 1)]);
  });
  await Promise.all(Array.from({ length: 10 }, (_, index) => increment(index % 2 ? first : second)));
  assert.equal(await metaValue(first, "counter"), "10");
});

test("read transactions see one snapshot and reject unknown modes", async (t) => {
  const db = await temporaryDatabase(t).open();
  await db.exec("INSERT INTO meta (key, value) VALUES ('r', '1')");
  const seen = await db.transaction(async (tx) => {
    assert.equal(tx.mode, "read");
    return (await tx.query("SELECT value FROM meta WHERE key = 'r'"))[0].value;
  }, { mode: "read" });
  assert.equal(seen, "1");
  await assert.rejects(db.transaction(() => undefined, { mode: "exclusive" }), TypeError);
});

test("a closed port refuses further use", async (t) => {
  const fixture = temporaryDatabase(t);
  const db = await openSqliteRevisorDb(fixture.path);
  await db.close();
  await db.close();
  await assert.rejects(db.query("SELECT 1"), DbPortMisuseError);
});

test("works with a multi-connection driver without serialising", async () => {
  const log = [];
  const connection = {
    query: async (sql) => {
      log.push(sql);
      return [{ ok: 1 }];
    },
    exec: async () => ({ changes: 0 }),
    commit: async () => log.push("COMMIT"),
    rollback: async () => log.push("ROLLBACK"),
  };
  const db = createDbPort({
    kind: "fake",
    singleConnection: false,
    query: connection.query,
    exec: connection.exec,
    begin: async (mode) => {
      log.push(`BEGIN ${mode}`);
      return connection;
    },
    close: async () => undefined,
  });
  await db.transaction((tx) => tx.query("SELECT 1"));
  assert.deepEqual(log, ["BEGIN write", "SELECT 1", "COMMIT"]);
  assert.throws(() => createDbPort({ singleConnection: true }, { limits: { maxIdleMs: 0 } }), TypeError);
});
