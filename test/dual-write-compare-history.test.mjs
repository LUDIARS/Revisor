import assert from "node:assert/strict";
import { existsSync, mkdtempSync, readdirSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { DualWriteTarget, SQLITE_TARGET, sqliteFileTarget } from "../src/db-target.mjs";
import {
  compareHistoryDirectory,
  readCompareHistory,
  saveCompareResult,
  summarizeCompareHistory,
} from "../src/dual-write/compare-history.mjs";
import { delayUntilHour, startDualWriteCompareSchedule } from "../src/dual-write/compare-schedule.mjs";
import { settleComparisons } from "../src/dual-write/dual-write-compare.mjs";
import {
  formatDualWriteStatus,
  parseDualWriteStatusArgs,
  runDualWriteStatusTool,
} from "../src/dual-write/dual-write-status-tool.mjs";
import { metaKeyRole } from "../src/state-copy/copy-schema.mjs";
import { DUAL_WRITE_DRIFT_KEY } from "../src/dual-write/dual-write-drift.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

// 毎晩の比較の結果の置き場・clean の数え方・時計・運用者の道具 (spec/feature/state-db-dual-write.md)。

const DAY = 24 * 60 * 60 * 1000;
const START = Date.parse("2026-12-01T03:00:00.000Z");

function anchor(t) {
  const directory = mkdtempSync(join(tmpdir(), "revisor-dual-history-"));
  t.after(() => removeFixture(directory));
  return join(directory, "revisor.db");
}

function result(at, overrides = {}) {
  return {
    at: new Date(at).toISOString(),
    primary: "sqlite",
    shadow: "postgres",
    outcome: "clean",
    attempts: 1,
    tables: {},
    mismatches: [],
    mismatchTotal: 0,
    counters: [],
    issues: { total: 0, byCode: {} },
    drift: { count: 0, lastAt: null, lastReason: null },
    ...overrides,
  };
}

test("seven clean days in a row are counted; a gap or a new miss restarts the count", (t) => {
  const path = anchor(t);
  for (let day = 0; day < 7; day += 1) saveCompareResult(path, result(START + day * DAY), { nowMs: START + day * DAY });
  let summary = summarizeCompareHistory(readCompareHistory(path));
  assert.equal(summary.consecutiveCleanDays, 7);

  // 写せなかった書き込みが 1 件増えた日は clean ではない (比べて ずれ が無くても)。
  const missed = saveCompareResult(path, result(START + 7 * DAY, { drift: { count: 1, lastAt: null, lastReason: "shadow_timeout" } }), { nowMs: START + 7 * DAY });
  assert.equal(missed.driftDelta, 1);
  assert.equal(missed.clean, false);
  // 次の日に増えていなければ clean に戻る。
  const steady = saveCompareResult(path, result(START + 8 * DAY, { drift: { count: 1, lastAt: null, lastReason: "shadow_timeout" } }), { nowMs: START + 8 * DAY });
  assert.equal(steady.driftDelta, 0);
  assert.equal(steady.clean, true);
  summary = summarizeCompareHistory(readCompareHistory(path));
  assert.equal(summary.consecutiveCleanDays, 1);

  // 結果の無い日があると数え直す。
  saveCompareResult(path, result(START + 10 * DAY, { drift: { count: 1 } }), { nowMs: START + 10 * DAY });
  assert.equal(summarizeCompareHistory(readCompareHistory(path)).consecutiveCleanDays, 1);
});

test("a failed, drifting or issue-carrying comparison is not clean, and the count follows the current primary", (t) => {
  const path = anchor(t);
  assert.equal(saveCompareResult(path, result(START, { outcome: "failed", reason: "db_error:08006", drift: null })).clean, false);
  assert.equal(saveCompareResult(path, result(START + DAY, { outcome: "drift" })).clean, false);
  assert.equal(saveCompareResult(path, result(START + 2 * DAY, { issues: { total: 1, byCode: { nul_in_text: 1 } } })).clean, false);
  saveCompareResult(path, result(START + 3 * DAY));
  // 読み替えた (正本が Postgres になった) 日から数え直す。 写せなかった数は正本ごとに持つ。
  const switched = saveCompareResult(path, result(START + 4 * DAY, { primary: "postgres", shadow: "sqlite" }));
  assert.equal(switched.clean, true);
  const summary = summarizeCompareHistory(readCompareHistory(path));
  assert.equal(summary.primary, "postgres");
  assert.equal(summary.consecutiveCleanDays, 1);
});

test("results older than 30 days are removed when a new one is saved", (t) => {
  const path = anchor(t);
  saveCompareResult(path, result(START), { nowMs: START });
  saveCompareResult(path, result(START + 29 * DAY), { nowMs: START + 29 * DAY });
  assert.equal(readCompareHistory(path).length, 2);
  saveCompareResult(path, result(START + 31 * DAY), { nowMs: START + 31 * DAY });
  const kept = readCompareHistory(path).map((entry) => entry.at);
  assert.deepEqual(kept, [new Date(START + 29 * DAY).toISOString(), new Date(START + 31 * DAY).toISOString()]);
  // 書きかけ・知らない名前のファイルは読まない。
  writeFileSync(join(compareHistoryDirectory(path), "notes.txt"), "x");
  writeFileSync(join(compareHistoryDirectory(path), "2026-12-31T05-00-00-000Z.json"), "{");
  assert.equal(readCompareHistory(path).length, 2);
});

test("only differences that stay put across attempts count as drift", () => {
  const moving = (digest) => ({
    ok: false,
    tables: {},
    counters: { nextPullRequestNumber: { source: 5, target: 5, match: true } },
    mismatches: [{ table: "jobs", primaryKey: "job-1", code: "digest_differs", sourceDigest: digest, targetDigest: "t" }],
    mismatchTotal: 1,
  });
  assert.equal(settleComparisons([moving("a"), moving("b")]).outcome, "unsettled", "a row being rewritten is in flight");
  const stuck = settleComparisons([moving("a"), moving("a")]);
  assert.equal(stuck.outcome, "drift");
  assert.equal(stuck.mismatchTotal, 1);
  assert.equal(settleComparisons([moving("a"), { ...moving("a"), ok: true }]).outcome, "clean");
  const counter = (target) => ({
    ok: false, tables: {}, mismatches: [], mismatchTotal: 0,
    counters: { nextPullRequestNumber: { source: 5, target, match: false } },
  });
  assert.deepEqual(settleComparisons([counter(4), counter(4)]).counters, [{ key: "nextPullRequestNumber", primary: 5, shadow: 4 }]);
  assert.equal(settleComparisons([counter(3), counter(4)]).outcome, "unsettled");
});

test("the drift marker stays on the database it happened on", () => {
  assert.equal(metaKeyRole(DUAL_WRITE_DRIFT_KEY), "local_marker");
});

test("the nightly clock runs at the given local hour and saves a failed comparison as not clean", async (t) => {
  const local = new Date(2026, 11, 9, 1, 30, 0, 0).getTime();
  assert.equal(delayUntilHour(local, 3), 90 * 60 * 1000);
  assert.equal(delayUntilHour(new Date(2026, 11, 9, 3, 0, 0, 0).getTime(), 3), DAY);

  const path = anchor(t);
  const database = new DualWriteTarget({ primary: SQLITE_TARGET, shadow: sqliteFileTarget(`${path}.shadow`) });
  const lines = [];
  const schedule = startDualWriteCompareSchedule({
    path,
    database,
    initialDelayMs: 60 * 60 * 1000,
    now: () => START,
    log: (line) => lines.push(line),
    compare: async () => {
      throw Object.assign(new Error("connection to a private host failed"), { code: "ECONNREFUSED" });
    },
  });
  t.after(() => schedule.stop());
  const saved = await schedule.runOnce();
  assert.equal(saved.outcome, "failed");
  assert.equal(saved.reason, "error:Error:ECONNREFUSED");
  assert.equal(saved.clean, false);
  assert.equal(lines.length, 1);
  assert.equal(lines[0].includes("private host"), false);
  assert.equal(readdirSync(compareHistoryDirectory(path)).length, 1);
  await schedule.stop();
  assert.equal(await schedule.runOnce(), null, "a stopped clock does not compare");
});

test("the status tool reads the saved results only and says when the next stage may start", (t) => {
  const path = anchor(t);
  assert.throws(() => parseDualWriteStatusArgs([]), /usage/);
  assert.throws(() => parseDualWriteStatusArgs(["status"]), /--db is required/);
  assert.throws(() => parseDualWriteStatusArgs(["status", "--db", path, "--force"]), /Unknown option/);
  let { result } = runDualWriteStatusTool(["status", "--db", path]);
  assert.equal(result.primary, null);
  assert.equal(result.readyForNextStage, false);
  assert.equal(existsSync(compareHistoryDirectory(path)), false, "reading does not create the folder");

  for (let day = 0; day < 7; day += 1) saveCompareResult(path, result_(day), { nowMs: START + day * DAY });
  ({ result } = runDualWriteStatusTool(["status", "--db", path, "--json"]));
  assert.equal(result.consecutiveCleanDays, 7);
  assert.equal(result.readyForNextStage, true);
  assert.match(formatDualWriteStatus(result), /readyForNextStage: true/);

  function result_(day) {
    return {
      at: new Date(START + day * DAY).toISOString(), primary: "sqlite", shadow: "postgres", outcome: "clean",
      issues: { total: 0, byCode: {} }, drift: { count: 0 },
    };
  }
});
