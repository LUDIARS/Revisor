// 二重書き (spec/feature/state-db-dual-write.md) を、SQLite と テスト用のクラスタの使い捨ての Postgres で回す。
// テスト用のクラスタの TEST_DATABASE_URL が要る。 無ければ skip せずに失敗する。
// 状態は合成したもの (test/helpers/state-copy-fixture.mjs)。 本番の DB は使わない。
import assert from "node:assert/strict";
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { DualWriteTarget, PostgresTarget, SQLITE_TARGET } from "../../src/db-target.mjs";
import { compareDualWrite } from "../../src/dual-write/dual-write-compare.mjs";
import { readDualWriteDrift } from "../../src/dual-write/dual-write-drift.mjs";
import { JobStore } from "../../src/job-store.mjs";
import { applyRetention } from "../../src/retention/retention-sweep.mjs";
import { openRevisorDb } from "../../src/revisor-db.mjs";
import { copyState, verifyState } from "../../src/state-copy/copy-engine.mjs";
import { LocalPrStore } from "../../src/state-store.mjs";
import { removeFixture } from "../helpers/fixture-cleanup.mjs";
import { cleanupScope, postgresDatabase } from "../helpers/revisor-db-backend.mjs";
import { populateState } from "../helpers/state-copy-fixture.mjs";

const DAY = 24 * 60 * 60 * 1000;

async function setup(t) {
  const scope = cleanupScope(t);
  const directory = mkdtempSync(join(tmpdir(), "revisor-dual-pg-"));
  scope.onDispose(() => removeFixture(directory));
  const path = join(directory, "revisor.db");
  const postgres = new PostgresTarget((await postgresDatabase(scope)).url);
  return {
    path,
    postgres,
    stageD: new DualWriteTarget({ primary: SQLITE_TARGET, shadow: postgres }),
    stageE: new DualWriteTarget({ primary: postgres, shadow: SQLITE_TARGET }),
  };
}

async function verify(path, source, target) {
  const sourceDb = await openRevisorDb(path, { readOnly: true, database: source });
  const targetDb = await openRevisorDb(path, { readOnly: true, database: target });
  try {
    return await verifyState({ source: sourceDb, target: targetDb });
  } finally {
    await sourceDb.close();
    await targetDb.close();
  }
}

function input(index) {
  return {
    repository: "LUDIARS/Product",
    title: `dual pg ${index}`,
    body: "",
    author: "neco",
    headRef: `feat/dual-pg-${index}`,
    baseRef: "main",
    headSha: String(index % 10).repeat(39) + "e",
    baseSha: "b".repeat(40),
  };
}

test("copy, then dual write with SQLite as the primary keeps Postgres equal, sequences included", async (t) => {
  const { path, postgres, stageD } = await setup(t);
  await populateState({ path, database: SQLITE_TARGET });
  const source = await openRevisorDb(path, { database: SQLITE_TARGET });
  const target = await openRevisorDb(path, { database: postgres });
  try {
    assert.equal((await copyState({ source, target })).outcome, "copied");
  } finally {
    await source.close();
    await target.close();
  }

  const store = new LocalPrStore({ path, database: stageD, legacyPath: path });
  const jobs = new JobStore({ path, database: stageD, legacyPath: path });
  try {
    const created = await store.createPullRequest(input(10));
    assert.equal(created.number, 6);
    await jobs.enqueue({ localPrId: created.id, repository: "LUDIARS/Product", number: created.number, headSha: "h10", reviewLane: "fast" });
    const claimed = await jobs.claimNext();
    await jobs.settle(claimed.id, { status: "completed" });
  } finally {
    await store.close();
    await jobs.close();
  }
  const db = await openRevisorDb(path, { database: stageD });
  try {
    await applyRetention(db, { nowMs: Date.parse("2026-11-01T00:00:00.000Z") + 3 * 365 * DAY });
    assert.equal((await readDualWriteDrift(db)).count, 0);
  } finally {
    await db.close();
  }
  const verified = await verify(path, SQLITE_TARGET, postgres);
  assert.equal(verified.verification.ok, true, JSON.stringify(verified.verification));

  const compared = await compareDualWrite({ path, database: stageD, sleep: async () => {} });
  assert.equal(compared.outcome, "clean");
  assert.equal(compared.shadow, "postgres");
});

test("reading from Postgres with SQLite as the shadow keeps both equal and row locks on", async (t) => {
  const { path, postgres, stageD, stageE } = await setup(t);
  await populateState({ path, database: stageD });
  const store = new LocalPrStore({ path, database: stageE, legacyPath: path });
  const first = new JobStore({ path, database: stageE, legacyPath: path });
  const second = new JobStore({ path, database: stageE, legacyPath: path });
  try {
    const created = await store.createPullRequest(input(11));
    assert.equal(created.number, 6);
    for (let index = 0; index < 4; index += 1) {
      await first.enqueue({ localPrId: created.id, repository: "LUDIARS/Product", number: created.number, headSha: `h11-${index}` });
    }
    const claims = await Promise.all([first.claimNext(), second.claimNext(), first.claimNext(), second.claimNext()]);
    const ids = claims.filter(Boolean).map((job) => job.id);
    assert.equal(new Set(ids).size, ids.length, "two queues never take the same job");
  } finally {
    await store.close();
    await first.close();
    await second.close();
  }
  const verified = await verify(path, postgres, SQLITE_TARGET);
  assert.equal(verified.verification.ok, true, JSON.stringify(verified.verification));
  const compared = await compareDualWrite({ path, database: stageE, sleep: async () => {} });
  assert.equal(compared.outcome, "clean");
  assert.equal(compared.primary, "postgres");
});
