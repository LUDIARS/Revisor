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
import { queryOne } from "./db-port.mjs";
import { openSqliteRevisorDb } from "./sqlite-revisor-db.mjs";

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

export function resolveDbPath(env = process.env) {
  return env[DB_PATH_ENV] ?? join(dirname(resolveConfigPath(env)), "revisor.db");
}

export function parseRepositoryRecord(record) {
  // Older registrations lack this key in the existing JSON column.
  return { augurBlockTimeoutMs: DEFAULT_AUGUR_BLOCK_TIMEOUT_MS, ...JSON.parse(record) };
}

export async function readRegisteredRepository(path, repository) {
  const db = await openRevisorDb(path, { readOnly: true });
  try {
    const row = await queryOne(
      db,
      "SELECT record FROM repositories WHERE lower(json_extract(record, '$.repository')) = lower(?)",
      [repository],
    );
    return row ? parseRepositoryRecord(row.record) : null;
  } finally {
    await db.close();
  }
}

/**
 * `path` に旧 JSON ファイルが居るならパースして返し、ファイルを `.migrated` へ退避する。
 * SQLite file / 不在 / 空なら null。 パースできない内容は呼び出し側の「unreadable」契約へ
 * そのまま投げる — 退避は妥当な JSON を確認できたときだけ行い、壊れたファイルを
 * 黙って除けない。
 */
export function displaceLegacyJson(path) {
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
 * 状態 DB を開いて口 (`db-port.mjs`) を返す。 書ける口はスキーマを整えてから返す。
 * `readOnly` はスキーマを触らずに読むだけで開く。
 */
export function openRevisorDb(path, { readOnly = false } = {}) {
  return openSqliteRevisorDb(path, { readOnly });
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

/**
 * 採番カウンタを 1 つ進め、進める前の値を返す。 未初期化は 1 から始まる。
 * 書き込みのトランザクションの中で呼ぶこと (読んでから書くまでに割り込まれないため)。
 */
export async function takeCounter(tx, key) {
  const current = Number.parseInt(await getMeta(tx, key) ?? "1", 10);
  await setMeta(tx, key, current + 1);
  return current;
}
