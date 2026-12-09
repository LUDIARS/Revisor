import { setTimeout as delay } from "node:timers/promises";
import { openRevisorDb } from "../revisor-db.mjs";
import { verifyState } from "../state-copy/copy-engine.mjs";
import { readDualWriteDrift } from "./dual-write-drift.mjs";

// 二重書きの比較の 1 回分 (spec/feature/state-db-dual-write.md の SPEC-STATE-DB-DUAL-WRITE-COMPARE)。
//
// 写しの道具の突き合わせ (`verifyState`) を、正本を写す元・影を写す先として使う。 件数・主キーごとの
// ハッシュ・採番を比べ、PR 一覧の版 (`pr_list_revision`) は比べない (両側の trigger が別々に上げる)。
//
// サービスを止めずに比べるので、正本と影を読む瞬間の間に入った書き込みが「ずれ」に見える。 そこで
// 間を空けて `attempts` 回比べ、どれか 1 回でもずれが無ければ clean。 全部の回でずれたときは、
// 全部の回に同じハッシュのまま現れたずれ (動いていない行) だけを残る ずれ として数える。
//
// 結果は件数・主キー・ハッシュ・code・meta の鍵だけ (設計 §4.6)。 値は出さない。

export const DEFAULT_COMPARE_ATTEMPTS = 3;
/**
 * 比較は全部の行を 1 つのスナップショットで読むので、トランザクションの上限を長くする (既定は 30 秒)。
 * 読むだけの口なので、長くても書き込みの lock は持たない。
 */
export const COMPARE_TRANSACTION_LIMITS = Object.freeze({ maxDurationMs: 60 * 60_000, maxIdleMs: 60_000 });
export const DEFAULT_COMPARE_PAUSE_MS = 60_000;
const LISTED_LIMIT = 100;

function mismatchKey(mismatch) {
  return [mismatch.table, mismatch.primaryKey, mismatch.code, mismatch.sourceDigest ?? "", mismatch.targetDigest ?? ""].join("\u0000");
}

function counterKey(key, counter) {
  return `${key}\u0000${counter.source}\u0000${counter.target}`;
}

function intersect(sets) {
  const [first, ...rest] = sets;
  return new Set([...first].filter((key) => rest.every((set) => set.has(key))));
}

/** 何回かの比べの結果から、全部の回に残ったずれを選ぶ。 */
export function settleComparisons(verifications) {
  if (verifications.some((verification) => verification.ok)) {
    return { outcome: "clean", mismatches: [], mismatchTotal: 0, counters: [] };
  }
  const rowSets = verifications.map((verification) => new Set(verification.mismatches.map(mismatchKey)));
  const counterSets = verifications.map((verification) => new Set(Object.entries(verification.counters)
    .filter(([, counter]) => !counter.match)
    .map(([key, counter]) => counterKey(key, counter))));
  const rows = intersect(rowSets);
  const counters = intersect(counterSets);
  const last = verifications[verifications.length - 1];
  const mismatches = last.mismatches.filter((mismatch) => rows.has(mismatchKey(mismatch)));
  const stuckCounters = Object.entries(last.counters)
    .filter(([key, counter]) => counters.has(counterKey(key, counter)))
    .map(([key, counter]) => ({ key, primary: counter.source, shadow: counter.target }));
  // 表の件数だけがずれている (一覧に出ない行が多すぎる) 回が続いたときも、ずれとして扱う。
  const overflowing = verifications.every((verification) => verification.mismatchTotal > verification.mismatches.length);
  const settled = mismatches.length > 0 || stuckCounters.length > 0 || overflowing;
  return { outcome: settled ? "drift" : "unsettled", mismatches, mismatchTotal: rows.size, counters: stuckCounters };
}

function tableSummary(verification) {
  return Object.fromEntries(Object.entries(verification.tables).map(([name, table]) => [name, {
    primaryRows: table.sourceRows,
    shadowRows: table.targetRows,
    match: table.match,
  }]));
}

/**
 * 正本と影を読むだけで開き、比べる。 どちらにも書かない。
 *
 * @param options.path 状態の置き場 (SQLite のファイル)
 * @param options.database 二重書きの目標 (`DualWriteTarget`)
 */
export async function compareDualWrite({
  path,
  database,
  attempts = DEFAULT_COMPARE_ATTEMPTS,
  pauseMs = DEFAULT_COMPARE_PAUSE_MS,
  open = openRevisorDb,
  sleep = (ms) => delay(ms),
  now = () => new Date().toISOString(),
}) {
  if (database?.kind !== "dual") throw new TypeError("The dual-write comparison needs a dual-write target.");
  const startedAt = now();
  // サーバの中で走るので、SQLite は読むだけの別の順番待ちで開く (サーバの書き込みを止めない)。
  const options = { readOnly: true, limits: COMPARE_TRANSACTION_LIMITS, isolatedReader: true };
  const primary = await open(path, { ...options, database: database.primary });
  let shadow = null;
  try {
    shadow = await open(path, { ...options, database: database.shadow });
    const verifications = [];
    let report = null;
    for (let attempt = 1; attempt <= attempts; attempt += 1) {
      if (attempt > 1) await sleep(pauseMs);
      report = await verifyState({ source: primary, target: shadow, requireSqliteShape: primary.kind === "sqlite" });
      verifications.push(report.verification);
      if (report.verification.ok) break;
    }
    const settled = settleComparisons(verifications);
    const drift = await readDualWriteDrift(primary);
    return {
      at: startedAt,
      primary: primary.kind,
      shadow: shadow.kind,
      outcome: settled.outcome,
      attempts: verifications.length,
      tables: tableSummary(report.verification),
      mismatches: settled.mismatches.slice(0, LISTED_LIMIT).map(({ table, primaryKey, code, sourceDigest, targetDigest }) => ({
        table, primaryKey, code, primaryDigest: sourceDigest, shadowDigest: targetDigest,
      })),
      mismatchTotal: settled.mismatchTotal,
      counters: settled.counters,
      issues: { total: report.issues.total, byCode: report.issues.byCode },
      drift: { count: drift.count, lastAt: drift.lastAt, lastReason: drift.lastReason },
    };
  } finally {
    await shadow?.close();
    await primary.close();
  }
}
