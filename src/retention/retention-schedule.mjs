import { isLockHeld } from "../file-lock.mjs";
import { openRevisorDb } from "../revisor-db.mjs";
import { workerLogPath, workerPresencePath } from "../worker-spawn.mjs";
import { applyRetention, describeRetentionResult, prepareStateForRetention } from "./retention-sweep.mjs";
import { rotateWorkerLog } from "./worker-log-retention.mjs";

// サーバが持つ保存期間の掃除の時計 (spec/feature/state-retention.md)。
//
// - DB の持ち主のサーバ (`revisor serve`) だけが走らせる。 起動の少し後に 1 回、 その後は
//   6 時間ごと。 timer はプロセスを生かし続けない (unref)。
// - 1 回で移す以前の置き場の塊は `MAX_CONVERT_BATCHES` バッチまで (残りは次の回)。 サーバの
//   応答を長く止めないため。 一度に全部を移すのは運用者の道具 (scripts/state-retention.mjs)。
// - VACUUM はしない。 ファイルを縮めるのは運用者が手で行う (サービスを止め、バックアップを
//   取ってから)。
// - 失敗しても次の回にやり直す。 ログに出すのは数と誤りの文だけ (DB の誤りは redact 済み)。

export const RETENTION_INTERVAL_MS = 6 * 60 * 60 * 1000;
export const RETENTION_INITIAL_DELAY_MS = 60 * 1000;
export const MAX_CONVERT_BATCHES = 20;

/** ワーカーが居なければ、 期限を過ぎたワーカーのログを回す。 */
export function rotateIdleWorkerLog(jobsPath, nowMs) {
  if (isLockHeld(workerPresencePath(jobsPath))) return { rotated: false, reason: null };
  return rotateWorkerLog(workerLogPath(jobsPath), { nowMs });
}

export function startRetentionSchedule({
  path,
  database,
  jobsPath = path,
  intervalMs = RETENTION_INTERVAL_MS,
  initialDelayMs = RETENTION_INITIAL_DELAY_MS,
  now = Date.now,
  log = (line) => process.stdout.write(`${line}\n`),
  open = openRevisorDb,
  prepare = prepareStateForRetention,
} = {}) {
  let db = null;
  let prepared = false;
  let running = null;
  let stopped = false;

  async function sweep() {
    if (!prepared) {
      await prepare({ path, database });
      prepared = true;
    }
    db ??= await open(path, { database });
    const nowMs = now();
    const result = await applyRetention(db, { nowMs, maxConvertBatches: MAX_CONVERT_BATCHES });
    const workerLog = rotateIdleWorkerLog(jobsPath, nowMs);
    log(`Revisor retention: ${describeRetentionResult(result)} workerLogRotated=${workerLog.rotated}`);
    return result;
  }

  function runOnce() {
    if (stopped) return Promise.resolve(null);
    running ??= sweep()
      .catch((error) => {
        log(`Revisor retention failed: ${error instanceof Error ? error.message : String(error)}`);
        return null;
      })
      .finally(() => {
        running = null;
      });
    return running;
  }

  const first = setTimeout(runOnce, initialDelayMs);
  const repeat = setInterval(runOnce, intervalMs);
  first.unref?.();
  repeat.unref?.();

  return {
    runOnce,
    async stop() {
      stopped = true;
      clearTimeout(first);
      clearInterval(repeat);
      await running;
      await db?.close();
      db = null;
    },
  };
}
