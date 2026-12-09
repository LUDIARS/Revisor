import { resolve } from "node:path";
import { readCompareHistory, summarizeCompareHistory } from "./compare-history.mjs";

// 二重書きの比較の結果を見る運用者の道具 (spec/feature/state-db-dual-write.md の
// SPEC-STATE-DB-DUAL-WRITE-STATUS)。 保存した結果のファイルを読むだけで、DB は開かない
// (接続 URL も要らない)。
//
//   status --db <revisor.db> [--json]
//
// 次の段へ進む目安: いまの正本で、比較が `REQUIRED_CLEAN_DAYS` 日続けて clean (設計 §5.4 D)。

export const REQUIRED_CLEAN_DAYS = 7;

export class DualWriteStatusToolError extends Error {
  constructor(message) {
    super(message);
    this.name = "DualWriteStatusToolError";
  }
}

const USAGE = [
  "usage: node scripts/state-dual-write.mjs status --db <revisor.db> [--json]",
  "  shows the saved nightly comparisons of the dual write and how many days in a row were clean",
].join("\n");

export function parseDualWriteStatusArgs(args) {
  const [command, ...rest] = args;
  if (command !== "status") throw new DualWriteStatusToolError(USAGE);
  const options = { command, db: null, json: false };
  for (let index = 0; index < rest.length; index += 1) {
    const argument = rest[index];
    if (argument === "--db") {
      const next = rest[index + 1];
      if (next === undefined || next.startsWith("--")) throw new DualWriteStatusToolError(`--db needs a value.\n${USAGE}`);
      options.db = resolve(next);
      index += 1;
    } else if (argument === "--json") options.json = true;
    else throw new DualWriteStatusToolError(`Unknown option ${argument}.\n${USAGE}`);
  }
  if (!options.db) throw new DualWriteStatusToolError(`--db is required (the tool never reads a default place).\n${USAGE}`);
  return options;
}

export function runDualWriteStatusTool(args) {
  const options = parseDualWriteStatusArgs(args);
  const summary = summarizeCompareHistory(readCompareHistory(options.db));
  const latest = summary.latest;
  const result = {
    primary: summary.primary,
    consecutiveCleanDays: summary.consecutiveCleanDays,
    requiredCleanDays: REQUIRED_CLEAN_DAYS,
    readyForNextStage: summary.consecutiveCleanDays >= REQUIRED_CLEAN_DAYS,
    latest: latest && {
      at: latest.at,
      outcome: latest.outcome,
      clean: latest.clean,
      reason: latest.reason ?? null,
      mismatchTotal: latest.mismatchTotal ?? null,
      recordedMisses: latest.drift?.count ?? null,
      newMisses: latest.driftDelta ?? null,
    },
    days: summary.days,
  };
  return { options, result };
}

export function formatDualWriteStatus(result) {
  const lines = [
    `primary: ${result.primary ?? "(no comparison saved)"}`,
    `consecutiveCleanDays: ${result.consecutiveCleanDays} (needed: ${result.requiredCleanDays})`,
    `readyForNextStage: ${result.readyForNextStage}`,
  ];
  if (result.latest) {
    for (const [key, value] of Object.entries(result.latest)) lines.push(`latest.${key}: ${value}`);
  }
  for (const { day, clean } of result.days) lines.push(`day ${day}: ${clean ? "clean" : "not clean"}`);
  return lines.join("\n");
}
