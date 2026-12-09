import { getMeta, setMeta } from "../revisor-db.mjs";
import { RevisorDbError } from "../db-error.mjs";
import { TransactionLimitError } from "../db-transaction-handle.mjs";

// 二重書きで影へ写せなかった書き込みの記録 (spec/feature/state-db-dual-write.md の
// SPEC-STATE-DB-DUAL-WRITE-FAILURE)。
//
// 正本の meta に 1 つの鍵で持つ: 件数・最初と最後の時刻・最後の理由の code。 正本の書き込みと
// 同じトランザクションで足すので、正本に書けた書き込みのうち影に届かなかったものは必ず数に入る。
// 中身 (SQL・値・主キー) は持たない。 どの行がずれたかは毎晩の比較 (主キーとハッシュ) が拾う。
//
// 影へは写さない (正本の上で起きたことの印。 写しの道具も写さない: copy-schema.mjs の local_marker)。

export const DUAL_WRITE_DRIFT_KEY = "dual_write.drift";

/** 誤りを、ログと記録に出してよい理由の code にする (文・値・SQL は出さない)。 */
export function driftReason(error) {
  if (error?.dualWriteReason) return error.dualWriteReason;
  if (error instanceof RevisorDbError) return `db_error:${error.code ?? "unknown"}`;
  if (error instanceof TransactionLimitError) return `transaction_limit:${error.reason}`;
  const name = typeof error?.name === "string" && /^[A-Za-z]{1,40}$/.test(error.name) ? error.name : "Error";
  const code = typeof error?.code === "string" && /^[A-Z0-9_]{1,40}$/.test(error.code) ? `:${error.code}` : "";
  return `error:${name}${code}`;
}

function parse(value) {
  if (value === null) return null;
  try {
    const parsed = JSON.parse(value);
    return Number.isSafeInteger(parsed?.count) ? parsed : null;
  } catch {
    return null;
  }
}

/** 記録を読む。 無ければ件数 0。 口でもトランザクションの口でもよい。 */
export async function readDualWriteDrift(q) {
  const stored = parse(await getMeta(q, DUAL_WRITE_DRIFT_KEY));
  return stored ?? { count: 0, firstAt: null, lastAt: null, lastReason: null };
}

/** 正本のトランザクションの口 (写さない口) に 1 件足す。 */
export async function recordDualWriteDrift(tx, { reason, at }) {
  const current = await readDualWriteDrift(tx);
  await setMeta(tx, DUAL_WRITE_DRIFT_KEY, JSON.stringify({
    count: current.count + 1,
    firstAt: current.firstAt ?? at,
    lastAt: at,
    lastReason: reason,
  }));
}
