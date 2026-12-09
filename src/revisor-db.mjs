import {
  closeSync,
  constants,
  copyFileSync,
  existsSync,
  openSync,
  readFileSync,
  readSync,
  unlinkSync,
} from "node:fs";
import { dirname, join } from "node:path";
import { resolveConfigPath } from "./config.mjs";
import { DEFAULT_AUGUR_BLOCK_TIMEOUT_MS } from "./augur-block-timeout.mjs";
import { assertDbAccessAllowed } from "./db-access-boundary.mjs";
import { queryOne } from "./db-port.mjs";
import { openSqliteRevisorDb } from "./sqlite-revisor-db.mjs";
import { resolveDbTarget } from "./db-target.mjs";

// PR 記録と審査キューの正本を 1 つの database に置く。
// JSON ファイル + rename だった頃は、外部の読み手が state を開いているだけで
// atomic rename が EPERM になり、無関係な PR の審査が巻き添えで落ちた。
// SQLite (WAL) は読み手が書き手を壊せないので、この事故そのものが起きない。
//
// 呼ぶ側は database へ非同期の口 (`db-port.mjs`) 越しに触る。 中身はいま SQLite で、
// 後で Postgres の実装を同じ口へ差し込む。

const DB_PATH_ENV = "REVISOR_DB_PATH";

// SQLite file header (magic string) の先頭 15 バイト。 16 バイト目は NUL なので文字列
// 比較には含めない。 旧 JSON state と DB を同じパスで受けたとき、中身で区別する。
const SQLITE_MAGIC = "SQLite format 3";

function isSqliteFile(path) {
  const fd = openSync(path, "r");
  try {
    const header = Buffer.alloc(SQLITE_MAGIC.length);
    const bytes = readSync(fd, header, 0, header.length, 0);
    return header.subarray(0, bytes).toString("latin1") === SQLITE_MAGIC;
  } finally {
    closeSync(fd);
  }
}

/**
 * 状態の置き場の基準のパス。 SQLite ではこれが DB のファイルそのもの。
 *
 * Postgres に移った後も、このパスは置き場の基準として残す (DB のファイルとは関係なくなる):
 * publication lock (`<基準>.publication`)・merge 用の複製 (`<基準の dir>/merge-repositories`)・
 * ワーカーの presence と log (`<基準>.worker.*`) の名前と置き場はここから作る。 名前を変えないのは、
 * 切り替えの途中で新旧の版のプロセスが同じロックを共有するため。
 */
export function resolveStateAnchorPath(env = process.env) {
  return env[DB_PATH_ENV] ?? join(dirname(resolveConfigPath(env)), "revisor.db");
}

export function parseRepositoryRecord(record) {
  // Older registrations lack this key in the existing JSON column.
  return { augurBlockTimeoutMs: DEFAULT_AUGUR_BLOCK_TIMEOUT_MS, ...JSON.parse(record) };
}

/**
 * `path` に旧 JSON ファイルが居るならパースして返し、ファイルを `.migrated` へ退避する。
 * SQLite file / 不在 / 空なら null。 パースできない内容は呼び出し側の「unreadable」契約へ
 * そのまま投げる — 退避は妥当な JSON を確認できたときだけ行い、壊れたファイルを
 * 黙って除けない。
 */
export function displaceLegacyJson(path) {
  // 旧 JSON の退避も状態の書き換えなので、DB を開くのと同じ境界の内側でだけ行う。
  assertDbAccessAllowed();
  if (!existsSync(path)) return null;
  if (isSqliteFile(path)) return null;
  const raw = readFileSync(path, "utf8");
  // 併走プロセスが DB を作った直後、 ファイルは存在するのにまだ SQLite ヘッダが
  // 書かれていない一瞬がある。 その瞬間に読むと SQLite file と判定できず、 空文字を
  // 「壊れた旧 JSON」とみなして state ごと unreadable にしていた (8 プロセス同時起動で
  // 再現。 原因は `Unexpected end of JSON input`)。 空ファイルには退避すべき中身が無く、
  // SQLite はそのまま新規 DB として開けるので、 移行対象なしとして扱う。
  if (raw.length === 0) return null;
  // 上の header 読み取り後に別プロセスが初期化を終えることがある。 同じファイルを
  // 読み直した結果も SQLite なら、 legacy JSON として parse してはいけない。
  if (raw.startsWith(SQLITE_MAGIC)) return null;
  const value = JSON.parse(raw);
  archiveLegacyJson(path);
  return value;
}

/**
 * 旧 JSON を既存の退避ファイルを上書きせずに移す。 COPYFILE_EXCL で退避名を予約してから
 * 元を消すので、POSIX の rename が既存の `.migrated` を置換することもない。
 */
export function archiveLegacyJson(path) {
  for (let suffix = 0; ; suffix += 1) {
    const archivePath = suffix === 0 ? `${path}.migrated` : `${path}.migrated.${suffix}`;
    try {
      copyFileSync(path, archivePath, constants.COPYFILE_EXCL);
      unlinkSync(path);
      return archivePath;
    } catch (error) {
      if (error?.code === "EEXIST") continue;
      throw error;
    }
  }
}

/**
 * 状態 DB を開いて口 (`db-port.mjs`) を返す。 書ける口はスキーマを整えてから返す
 * (SQLite は開くたびにコードが整え、Postgres は台帳の migration を当てる)。
 * `readOnly` はスキーマを触らずに読むだけで開く。
 *
 * `limits` はトランザクションの上限 (`db-transaction-handle.mjs`)。 既定のままにし、サービスを止めて
 * 走らせる運用者の道具 (写しの道具) だけが長い上限を渡す。
 *
 * `database` はどの実装で開くか (`db-target.mjs`)。 既定は env から決める。 SQLite では
 * `path` のファイルを開き、Postgres では `path` を使わない。 どちらもこの入口を通る。
 */
export async function openRevisorDb(path, {
  readOnly = false,
  database = resolveDbTarget(),
  limits,
  isolatedReader = false,
} = {}) {
  // CLI・hook と宣言したプロセスでは開かない (spec/feature/db-access-boundary.md)。
  assertDbAccessAllowed();
  if (database.kind === "dual") return openDualWriteDb(path, { readOnly, database, limits, isolatedReader });
  if (database.kind === "postgres") {
    // driver (postgres.js) は Postgres を使うときだけ読み込む。
    const { openPostgresRevisorDb } = await import("./postgres/postgres-revisor-db.mjs");
    return openPostgresRevisorDb(database.connectionUrl(), { readOnly, limits });
  }
  return openSqliteRevisorDb(database.path ?? path, { readOnly, limits, isolatedReader });
}

/**
 * 二重書きの口 (spec/feature/state-db-dual-write.md)。 読むだけの口は正本だけを開く。
 * 影は最初の書き込みで開く (影が落ちていても正本で動く。 開けない間は写せなかった書き込みとして記録する)。
 */
async function openDualWriteDb(path, { readOnly, database, limits, isolatedReader }) {
  if (readOnly) return openRevisorDb(path, { readOnly, database: database.primary, limits, isolatedReader });
  const primary = await openRevisorDb(path, { database: database.primary, limits });
  const { createDualWritePort } = await import("./dual-write/dual-write-port.mjs");
  return createDualWritePort(primary, () => openRevisorDb(path, { database: database.shadow, limits }));
}

/** 口が SQLite のものか。 SQLite の時代の一回きりの移行や、開くたびのスキーマの整えに使う。 */
export function isSqliteDb(db) {
  return db.kind === "sqlite";
}

/**
 * 写さずに当てる口。 二重書きの口なら正本の口、それ以外はそのまま。 SQLite の一回きりの移行と
 * 形の整え (表・列・trigger の追加、旧 JSON の取り込み) は正本の SQLite だけに当て、影へは写さない
 * (影の Postgres は台帳の migration が、影の SQLite は正本だった頃の移行が形を持つ)。
 */
export function unmirrored(db) {
  return db.unmirrored ?? db;
}

// 以下の小さな読み書きは、 口 (db) にもトランザクションの口 (tx) にも使える。

export async function getMeta(db, key) {
  const row = await queryOne(db, "SELECT value FROM meta WHERE key = ?", [key]);
  return row ? row.value : null;
}

export async function setMeta(db, key, value) {
  await db.exec(
    "INSERT INTO meta (key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value",
    [key, String(value)],
  );
}

// Postgres では連番を sequence で持つ (設計 §2.2)。 SQLite の meta の採番の鍵と sequence の対応。
// SQLite から写すとき (R-7) は、meta の値 (次に渡す番号) を `setval(<sequence>, <値>, false)` で移す。
export const COUNTER_SEQUENCES = Object.freeze({
  nextPullRequestNumber: "revisor_pull_request_number_seq",
  nextFastLaneSequence: "revisor_fast_lane_seq",
});

/**
 * 採番カウンタを 1 つ進め、進める前の値を返す。 未初期化は 1 から始まる。
 * 書き込みのトランザクションの中で呼ぶこと (読んでから書くまでに割り込まれないため)。
 * Postgres では sequence から取る (トランザクションが rollback されても番号は戻らない)。
 */
export async function takeCounter(tx, key) {
  // 二重書きの口は正本で取り、影へ「次に渡す番号」を写す (dual-write-port.mjs)。
  if (typeof tx.takeCounter === "function") return tx.takeCounter(key);
  if (tx.kind === "postgres") {
    const sequence = COUNTER_SEQUENCES[key];
    if (!sequence) throw new TypeError(`No Postgres sequence for the counter '${key}'.`);
    // 名前は上の固定の表から来る。 外からの入力は混ざらない。
    return (await queryOne(tx, `SELECT nextval('${sequence}') AS value`)).value;
  }
  const current = Number.parseInt(await getMeta(tx, key) ?? "1", 10);
  await setMeta(tx, key, current + 1);
  return current;
}

/**
 * 採番カウンタの「次に渡す番号」を置く。 二重書きで、正本が取った番号を影へ写すときに使う。
 * SQLite は meta、Postgres は `setval(<sequence>, next, false)` (次の nextval が next を返す。
 * setval はトランザクションを rollback しても戻らない)。
 */
export async function setCounterNext(tx, key, next) {
  if (!Number.isSafeInteger(next) || next < 1) throw new TypeError(`Invalid next value for the counter '${key}'.`);
  if (tx.kind === "postgres") {
    const sequence = COUNTER_SEQUENCES[key];
    if (!sequence) throw new TypeError(`No Postgres sequence for the counter '${key}'.`);
    await tx.query(`SELECT setval('${sequence}', ?, false)`, [next]);
    return;
  }
  await setMeta(tx, key, next);
}
