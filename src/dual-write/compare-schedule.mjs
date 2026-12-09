import { saveCompareResult } from "./compare-history.mjs";
import { compareDualWrite } from "./dual-write-compare.mjs";
import { driftReason } from "./dual-write-drift.mjs";

// 毎晩の比較の時計 (spec/feature/state-db-dual-write.md の SPEC-STATE-DB-DUAL-WRITE-COMPARE)。
//
// - 二重書きを設定したサーバ (`revisor serve`) だけが走らせる。 ワーカーは走らせない。
// - 起動の少し後に 1 回 (切り替えの直後に結果を見るため)、その後は毎日、この PC の時刻で `hour` 時に。
//   timer はプロセスを生かし続けない (unref)。 同時に 2 回は走らせない。
// - 結果は `<錨>.dual-write-compare/` に保存し、30 日より古いものを消す (compare-history.mjs)。
// - ログに出すのは結果の code と数だけ。

export const COMPARE_HOUR = 3;
export const COMPARE_INITIAL_DELAY_MS = 10 * 60 * 1000;

/** 次の `hour` 時 (この PC の時刻) までの ms。 */
export function delayUntilHour(nowMs, hour = COMPARE_HOUR) {
  const next = new Date(nowMs);
  next.setHours(hour, 0, 0, 0);
  if (next.getTime() <= nowMs) next.setDate(next.getDate() + 1);
  return next.getTime() - nowMs;
}

function describe(saved) {
  const parts = [`outcome=${saved.outcome}`, `clean=${saved.clean}`];
  if (saved.reason) parts.push(`reason=${saved.reason}`);
  if (Number.isSafeInteger(saved.mismatchTotal)) parts.push(`mismatches=${saved.mismatchTotal}`);
  if (saved.drift) parts.push(`recordedMisses=${saved.drift.count}`, `newMisses=${saved.driftDelta}`);
  return parts.join(" ");
}

export function startDualWriteCompareSchedule({
  path,
  database,
  hour = COMPARE_HOUR,
  initialDelayMs = COMPARE_INITIAL_DELAY_MS,
  now = Date.now,
  log = (line) => process.stdout.write(`${line}\n`),
  compare = compareDualWrite,
  save = saveCompareResult,
}) {
  let running = null;
  let stopped = false;
  let timer = null;

  async function runCompare() {
    let result;
    try {
      result = await compare({ path, database });
    } catch (error) {
      result = {
        at: new Date(now()).toISOString(),
        primary: database.primary.kind,
        shadow: database.shadow.kind,
        outcome: "failed",
        reason: driftReason(error),
        drift: null,
      };
    }
    const saved = save(path, result, { nowMs: now() });
    log(`Revisor dual write compare: ${describe(saved)}`);
    return saved;
  }

  function runOnce() {
    if (stopped) return Promise.resolve(null);
    running ??= runCompare()
      .catch((error) => {
        log(`Revisor dual write compare could not save its result (${driftReason(error)}).`);
        return null;
      })
      .finally(() => {
        running = null;
      });
    return running;
  }

  function schedule(delayMs) {
    if (stopped) return;
    timer = setTimeout(() => {
      runOnce().finally(() => schedule(delayUntilHour(now(), hour)));
    }, delayMs);
    timer.unref?.();
  }

  schedule(initialDelayMs);

  return {
    runOnce,
    async stop() {
      stopped = true;
      clearTimeout(timer);
      await running;
    },
  };
}
