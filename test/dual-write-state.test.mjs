import assert from "node:assert/strict";
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import test from "node:test";
import { DualWriteTarget, SQLITE_TARGET, sqliteFileTarget } from "../src/db-target.mjs";
import { readCompareHistory, saveCompareResult, summarizeCompareHistory } from "../src/dual-write/compare-history.mjs";
import { compareDualWrite } from "../src/dual-write/dual-write-compare.mjs";
import { JobStore } from "../src/job-store.mjs";
import { applyRetention } from "../src/retention/retention-sweep.mjs";
import { getMeta, openRevisorDb, setMeta } from "../src/revisor-db.mjs";
import { verifyState } from "../src/state-copy/copy-engine.mjs";
import { LocalPrStore } from "../src/state-store.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";
import { prepareSqliteShadow } from "./helpers/revisor-db-backend.mjs";
import { populateState } from "./helpers/state-copy-fixture.mjs";

// 二重書きを状態 DB の全体で確かめる (spec/feature/state-db-dual-write.md)。 正本も影も SQLite の
// ファイル (A と B) にして、アプリの store・保存期間の掃除・読み替え (正本を入れ替える) を通し、
// 写しの道具の突き合わせ (verifyState) で両側が同じになることを見る。 Postgres を相手にするのは
// test/db/dual-write-postgres.test.mjs (npm run test:db)。

const DAY = 24 * 60 * 60 * 1000;

async function sides(t) {
  const directory = mkdtempSync(join(tmpdir(), "revisor-dual-state-"));
  t.after(() => removeFixture(directory));
  const primaryPath = join(directory, "revisor.db");
  const shadow = await prepareSqliteShadow(join(directory, "shadow.db"));
  return {
    directory,
    primaryPath,
    shadowPath: shadow.path,
    stageD: new DualWriteTarget({ primary: SQLITE_TARGET, shadow }),
    // 読み替え (段階 E): 影だった側を正本にし、元の正本へ写す。
    stageE: new DualWriteTarget({ primary: sqliteFileTarget(shadow.path), shadow: sqliteFileTarget(primaryPath) }),
  };
}

async function verifySides(primaryPath, shadowPath) {
  const source = await openRevisorDb(primaryPath, { readOnly: true, database: SQLITE_TARGET });
  const target = await openRevisorDb(shadowPath, { readOnly: true, database: SQLITE_TARGET });
  try {
    return await verifyState({ source, target });
  } finally {
    await source.close();
    await target.close();
  }
}

function pullRequestInput(index) {
  return {
    repository: "LUDIARS/Product",
    title: `dual ${index}`,
    body: "",
    author: "neco",
    headRef: `feat/dual-${index}`,
    baseRef: "main",
    headSha: String(index % 10).repeat(39) + "f",
    baseSha: "b".repeat(40),
  };
}

test("every table, counter and delete reaches the shadow while SQLite is the primary", async (t) => {
  const { primaryPath, shadowPath, stageD } = await sides(t);
  await populateState({ path: primaryPath, database: stageD });
  const verified = await verifySides(primaryPath, shadowPath);
  assert.equal(verified.verification.ok, true, JSON.stringify(verified.verification.mismatches));
  assert.equal(verified.issues.total, 0);
  for (const name of ["repositories", "pull_requests", "pull_request_anatomia", "pull_request_blobs", "jobs", "job_previous_reviews", "push_handoffs"]) {
    assert.ok(verified.verification.tables[name].sourceRows > 0, name);
  }
  assert.equal(verified.verification.counters.nextPullRequestNumber.target, 6);

  // 保存期間の掃除 (消す) も両方に当たる。
  const db = await openRevisorDb(primaryPath, { database: stageD });
  try {
    const result = await applyRetention(db, { nowMs: Date.parse("2026-11-01T00:00:00.000Z") + 3 * 365 * DAY });
    assert.ok(result.pullRequestsDeleted > 0, JSON.stringify(result));
  } finally {
    await db.close();
  }
  const afterRetention = await verifySides(primaryPath, shadowPath);
  assert.equal(afterRetention.verification.ok, true, JSON.stringify(afterRetention.verification.mismatches));
  assert.ok(afterRetention.verification.tables.pull_requests.sourceRows < verified.verification.tables.pull_requests.sourceRows);
});

test("switching reads to the other side keeps both sides equal and the numbers moving forward", async (t) => {
  const { primaryPath, shadowPath, stageD, stageE } = await sides(t);
  await populateState({ path: primaryPath, database: stageD });

  // 読み替え: B が正本。 採番は B から続く。
  const store = new LocalPrStore({ path: primaryPath, database: stageE, legacyPath: primaryPath });
  const jobs = new JobStore({ path: primaryPath, database: stageE, legacyPath: primaryPath });
  try {
    const created = await store.createPullRequest(pullRequestInput(7));
    assert.equal(created.number, 6);
    await jobs.enqueue({ localPrId: created.id, repository: "LUDIARS/Product", number: created.number, headSha: "h7", reviewLane: "fast" });
    const claimed = await jobs.claimNext();
    assert.ok(claimed);
    await jobs.settle(claimed.id, { status: "completed" });
  } finally {
    await store.close();
    await jobs.close();
  }
  const inE = await verifySides(shadowPath, primaryPath);
  assert.equal(inE.verification.ok, true, JSON.stringify(inE.verification.mismatches));
  assert.equal(inE.verification.counters.nextPullRequestNumber.source, 7);

  // 戻す: 正本を A に戻しても、A は全部の書き込みを受けている。
  const back = new LocalPrStore({ path: primaryPath, database: stageD, legacyPath: primaryPath });
  try {
    assert.equal((await back.createPullRequest(pullRequestInput(8))).number, 7);
  } finally {
    await back.close();
  }
  const afterBack = await verifySides(primaryPath, shadowPath);
  assert.equal(afterBack.verification.ok, true, JSON.stringify(afterBack.verification.mismatches));
});

test("the comparison is clean on equal sides and names a row that stays different", async (t) => {
  const { primaryPath, shadowPath, stageD } = await sides(t);
  const { pullRequests } = await populateState({ path: primaryPath, database: stageD });
  const now = (() => {
    let value = Date.parse("2026-12-01T03:00:00.000Z");
    return () => new Date(value += DAY).toISOString();
  })();

  const clean = await compareDualWrite({ path: primaryPath, database: stageD, now, sleep: async () => {} });
  assert.equal(clean.outcome, "clean");
  assert.equal(clean.attempts, 1);
  assert.equal(clean.drift.count, 0);
  const savedClean = saveCompareResult(primaryPath, clean, { nowMs: Date.parse(clean.at) });
  assert.equal(savedClean.clean, true);

  // 影の 1 行を直接書き換える (写せなかった書き込みの代わり)。
  const raw = new DatabaseSync(shadowPath);
  try {
    raw.prepare("UPDATE pull_requests SET record = ? WHERE id = ?").run("{}", pullRequests[0].id);
  } finally {
    raw.close();
  }
  let pauses = 0;
  const drift = await compareDualWrite({
    path: primaryPath, database: stageD, now, attempts: 2, sleep: async () => { pauses += 1; },
  });
  assert.equal(pauses, 1);
  assert.equal(drift.outcome, "drift");
  assert.equal(drift.attempts, 2);
  assert.deepEqual(drift.mismatches.map(({ table, primaryKey, code }) => [table, primaryKey, code]),
    [["pull_requests", pullRequests[0].id, "digest_differs"]]);
  assert.equal(JSON.stringify(drift).includes("dual 0"), false, "the result has no row values");
  saveCompareResult(primaryPath, drift, { nowMs: Date.parse(drift.at) });

  const summary = summarizeCompareHistory(readCompareHistory(primaryPath));
  assert.equal(summary.primary, "sqlite");
  assert.equal(summary.consecutiveCleanDays, 0);
  assert.deepEqual(summary.days.map(({ clean: isClean }) => isClean), [true, false]);
});

test("the comparison's reader does not hold up writes in the same process", async (t) => {
  const { primaryPath } = await sides(t);
  const writer = await openRevisorDb(primaryPath, { database: SQLITE_TARGET });
  const reader = await openRevisorDb(primaryPath, { readOnly: true, database: SQLITE_TARGET, isolatedReader: true });
  try {
    let release;
    let started;
    const reading = reader.transaction(async (q) => {
      await q.query("SELECT count(*) AS count FROM meta");
      await new Promise((resolve) => {
        release = resolve;
        started();
      });
      return (await q.query("SELECT value FROM meta WHERE key = ?", ["written-meanwhile"])).length;
    }, { mode: "read" });
    await new Promise((resolve) => {
      started = resolve;
    });
    await setMeta(writer, "written-meanwhile", "1");
    release();
    assert.equal(await reading, 0, "the reader keeps its snapshot");
    assert.equal(await getMeta(writer, "written-meanwhile"), "1");
  } finally {
    await reader.close();
    await writer.close();
  }
});
