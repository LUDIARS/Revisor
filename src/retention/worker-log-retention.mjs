import { appendFileSync, closeSync, openSync, readSync, statSync, truncateSync } from "node:fs";
import { RETENTION_DAYS } from "./retention-policy.mjs";

// ワーカーのログ (`<状態の錨>.worker.log`) の保存期間 (spec/feature/state-retention.md)。
//
// ログは 1 本のファイルで、 先頭の 1 行に「この区切りを始めた時刻」を書く。 区切りを始めてから
// 14 日を過ぎたら、 次にワーカーを起動するとき (またはワーカーが居ないときの掃除) に中身を捨てて
// 新しい区切りを始める。 だから中身は 14 日より古くならない。 稼働中のワーカーが書いている
// ファイルは rename できない (Windows) ので、 切り詰めで回す。 先頭の行が無い以前のログは、
// ファイルの作成時刻 (取れなければ更新時刻) を区切りの始まりとみなす。

const HEADER_PREFIX = "# revisor worker log since ";
const HEADER_PROBE_BYTES = 64;
const DAY_MS = 24 * 60 * 60 * 1000;

function header(nowMs) {
  return `${HEADER_PREFIX}${new Date(nowMs).toISOString()}\n`;
}

function readHead(path) {
  const fd = openSync(path, "r");
  try {
    const buffer = Buffer.alloc(HEADER_PROBE_BYTES);
    const bytes = readSync(fd, buffer, 0, buffer.length, 0);
    return buffer.subarray(0, bytes).toString("utf8");
  } finally {
    closeSync(fd);
  }
}

/** ログの区切りの始まり (ms)。 ファイルが無ければ null。 */
export function workerLogSegmentStart(path) {
  const stat = statSync(path, { throwIfNoEntry: false });
  if (!stat) return null;
  const head = readHead(path);
  if (head.startsWith(HEADER_PREFIX)) {
    const parsed = Date.parse(head.slice(HEADER_PREFIX.length).split("\n")[0]);
    if (Number.isFinite(parsed)) return parsed;
  }
  return stat.birthtimeMs > 0 ? stat.birthtimeMs : stat.mtimeMs;
}

/**
 * 期限 (既定 14 日) を過ぎた、 または `maxBytes` を超えたログを切り詰め、 新しい区切りを始める。
 * ファイルが無ければ区切りの行だけを書いて作る (持ち主だけが読めるモード)。
 * ワーカーがログを開いていない時に呼ぶこと (起動の直前、 またはワーカーが居ないとき)。
 *
 * @returns {{ rotated: boolean, reason: "age" | "size" | null }}
 */
export function rotateWorkerLog(path, {
  nowMs = Date.now(),
  maxAgeDays = RETENTION_DAYS.workerLog,
  maxBytes = Infinity,
} = {}) {
  const stat = statSync(path, { throwIfNoEntry: false });
  if (!stat) {
    appendFileSync(path, header(nowMs), { mode: 0o600 });
    return { rotated: false, reason: null };
  }
  const reason = workerLogSegmentStart(path) < nowMs - maxAgeDays * DAY_MS
    ? "age"
    : stat.size > maxBytes ? "size" : null;
  if (reason === null) return { rotated: false, reason };
  truncateSync(path, 0);
  appendFileSync(path, header(nowMs));
  return { rotated: true, reason };
}
