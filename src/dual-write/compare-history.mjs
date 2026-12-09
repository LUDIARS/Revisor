import { mkdirSync, readdirSync, readFileSync, renameSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";

// 毎晩の比較の結果の置き場 (spec/feature/state-db-dual-write.md の SPEC-STATE-DB-DUAL-WRITE-HISTORY)。
//
// - 置き場は状態の錨の隣の `<錨>.dual-write-compare/`。 1 回の結果を 1 つの JSON にする。
// - 中身は比較の結果 (件数・主キー・ハッシュ・code) と、それから決めた clean の印だけ。 値は持たない。
// - 30 日より古い結果は、保存するたびに消す (設計 §4.6、写しの道具の報告と同じ扱い)。
// - 「何日続けて clean か」を数える。 切り替えの段へ進む目安 (7 日) に使う。

export const COMPARE_HISTORY_RETENTION_DAYS = 30;
const DAY_MS = 24 * 60 * 60 * 1000;
const FILE_PATTERN = /^(\d{4}-\d{2}-\d{2}T\d{2}-\d{2}-\d{2}(?:-\d{3})?Z)\.json$/;

export function compareHistoryDirectory(anchorPath) {
  return `${anchorPath}.dual-write-compare`;
}

function fileNameFor(at) {
  return `${new Date(at).toISOString().replace(/[:.]/g, "-")}.json`;
}

function timeOfFile(name) {
  const match = FILE_PATTERN.exec(name);
  if (!match) return null;
  const [date, time] = match[1].split("T");
  const [hours, minutes, seconds, millis = "000"] = time.replace(/Z$/, "").split("-");
  const value = Date.parse(`${date}T${hours}:${minutes}:${seconds}.${millis}Z`);
  return Number.isFinite(value) ? value : null;
}

function listFiles(directory) {
  try {
    return readdirSync(directory)
      .map((name) => ({ name, at: timeOfFile(name) }))
      .filter((entry) => entry.at !== null)
      .sort((left, right) => left.at - right.at);
  } catch (error) {
    if (error?.code === "ENOENT") return [];
    throw error;
  }
}

/** 保存した結果を古い順に読む。 読めないファイルは飛ばす。 */
export function readCompareHistory(anchorPath) {
  const directory = compareHistoryDirectory(anchorPath);
  const results = [];
  for (const { name } of listFiles(directory)) {
    try {
      results.push(JSON.parse(readFileSync(join(directory, name), "utf8")));
    } catch {
      // 書きかけ・壊れたファイルは数えない (clean の数え方では「その日の結果が無い」になる)。
    }
  }
  return results;
}

/** 30 日より古い結果を消す。 消した数を返す。 */
export function pruneCompareHistory(anchorPath, { nowMs = Date.now(), retentionDays = COMPARE_HISTORY_RETENTION_DAYS } = {}) {
  const directory = compareHistoryDirectory(anchorPath);
  const cutoff = nowMs - retentionDays * DAY_MS;
  let removed = 0;
  for (const { name, at } of listFiles(directory)) {
    if (at >= cutoff) continue;
    rmSync(join(directory, name), { force: true });
    removed += 1;
  }
  return removed;
}

/**
 * 比較の結果に clean の印を付けて保存する。
 * clean = 比べて ずれ が無い・写す元の問題が 0・前回 (同じ正本の結果) から「写せなかった書き込み」が増えていない。
 */
export function saveCompareResult(anchorPath, result, { nowMs = Date.now() } = {}) {
  const previous = readCompareHistory(anchorPath)
    .filter((entry) => entry.primary === result.primary && Number.isSafeInteger(entry.drift?.count))
    .at(-1);
  const driftCount = result.drift?.count ?? 0;
  const driftDelta = Math.max(0, driftCount - (previous?.drift.count ?? 0));
  const saved = {
    ...result,
    driftDelta,
    clean: result.outcome === "clean" && (result.issues?.total ?? 0) === 0 && driftDelta === 0,
  };
  const directory = compareHistoryDirectory(anchorPath);
  mkdirSync(directory, { recursive: true });
  const path = join(directory, fileNameFor(result.at ?? nowMs));
  // 書きかけを読ませない (読む側は名前が .json で終わるものだけを読む)。
  writeFileSync(`${path}.tmp`, `${JSON.stringify(saved, null, 2)}\n`, { mode: 0o600 });
  renameSync(`${path}.tmp`, path);
  pruneCompareHistory(anchorPath, { nowMs });
  return saved;
}

function dayOf(at) {
  return new Date(at).toISOString().slice(0, 10);
}

/**
 * いまの正本で、何日続けて clean か。 日 (UTC) ごとに、その日の結果が全部 clean なら clean の日。
 * 最後に結果のある日から遡り、結果の無い日・clean でない日で止まる。
 */
export function summarizeCompareHistory(results) {
  const latest = results.at(-1) ?? null;
  if (!latest) return { latest: null, primary: null, consecutiveCleanDays: 0, days: [] };
  const days = new Map();
  for (const result of results.filter((entry) => entry.primary === latest.primary)) {
    const day = dayOf(result.at);
    days.set(day, (days.get(day) ?? true) && result.clean === true);
  }
  let streak = 0;
  let cursor = Date.parse(`${dayOf(latest.at)}T00:00:00.000Z`);
  while (days.get(dayOf(cursor)) === true) {
    streak += 1;
    cursor -= DAY_MS;
  }
  return {
    latest,
    primary: latest.primary,
    consecutiveCleanDays: streak,
    days: [...days].map(([day, clean]) => ({ day, clean })),
  };
}
