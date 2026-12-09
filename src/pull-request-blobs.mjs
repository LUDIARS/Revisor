import { createHash } from "node:crypto";
import { gunzipSync, gzipSync } from "node:zlib";
import { queryOne } from "./db-port.mjs";
import { RevisorError } from "./errors.mjs";

// PR の大きな塊 (Anatomia の解析結果と審査レポート本文) の置き場 (spec/feature/state-retention.md)。
//
// - 塊は `pull_request_blobs` に、 JSON の本文を gzip で縮めたバイト列 (SQLite は BLOB、Postgres は
//   bytea) として置く。 列は PR の id・種類・試行の id (審査 job の id)・本文のハッシュ・元の大きさ。
// - 一覧や状態の取得はこの表を読まない。 単一 PR を開いたときだけ読む (遅れて読む)。
// - 以前の置き場 (`pull_request_anatomia` / `pull_request_review_reports` の text) に行が残って
//   いれば、 そちらを優先して読む。 新しいコードはそこへ書かないので、 そこに在る行は移し替えの
//   前の値か、 切り替えの途中に古いコードのプロセスが書いた値で、 どちらにしてもその PR の最新。
//   書くときに古い行を消すので、 以後は新しい置き場だけが残る。
// - 残っている古い行は、 保存期間の掃除 (`retention/`) が小分けに新しい置き場へ移す。

export const BLOB_KINDS = Object.freeze({
  ANATOMIA: "anatomia",
  REVIEW_REPORT: "review_report",
});

/** 種類ごとの以前の置き場。 名前は固定の表から来る (外からの入力は混ざらない)。 */
export const LEGACY_BLOB_TABLES = Object.freeze({
  [BLOB_KINDS.ANATOMIA]: "pull_request_anatomia",
  [BLOB_KINDS.REVIEW_REPORT]: "pull_request_review_reports",
});

const KNOWN_KINDS = new Set(Object.values(BLOB_KINDS));
const ENCODING = "gzip";

/** 塊の本文がハッシュと合わない、または知らない形で縮められている。 */
export class BlobIntegrityError extends RevisorError {
  constructor(message) {
    super(message);
    this.name = "BlobIntegrityError";
  }
}

function assertKind(kind) {
  if (!KNOWN_KINDS.has(kind)) throw new TypeError(`Unknown pull request blob kind '${kind}'.`);
}

function sha256(bytes) {
  return createHash("sha256").update(bytes).digest("hex");
}

/** JSON の本文 (文字列) を縮める。 */
export function encodeBlobText(text) {
  const raw = Buffer.from(text, "utf8");
  const body = gzipSync(raw);
  return { encoding: ENCODING, sha256: sha256(raw), rawBytes: raw.length, storedBytes: body.length, body };
}

/** 値を JSON にして縮める。 */
export function encodeBlob(value) {
  return encodeBlobText(JSON.stringify(value));
}

/** 縮めた行を元の値へ戻す。 ハッシュが合わなければ断る (壊れた本文を黙って返さない)。 */
export function decodeBlob(row) {
  if (row.encoding !== ENCODING) {
    throw new BlobIntegrityError(`A pull request blob uses an unknown encoding '${row.encoding}'.`);
  }
  const raw = gunzipSync(row.body);
  if (sha256(raw) !== row.sha256) {
    throw new BlobIntegrityError("A pull request blob does not match its recorded hash.");
  }
  return JSON.parse(raw.toString("utf8"));
}

async function readLegacy(db, id, kind) {
  const row = await queryOne(db, `SELECT record FROM ${LEGACY_BLOB_TABLES[kind]} WHERE id = ?`, [id]);
  return row ? JSON.parse(row.record) : undefined;
}

/** 塊を読む。 行が無ければ undefined (記録にキーが無かった状態)。 */
export async function readBlob(db, id, kind) {
  assertKind(kind);
  const legacy = await readLegacy(db, id, kind);
  if (legacy !== undefined) return legacy;
  const row = await queryOne(
    db,
    "SELECT encoding, sha256, body FROM pull_request_blobs WHERE pull_request_id = ? AND kind = ?",
    [id, kind],
  );
  return row ? decodeBlob(row) : undefined;
}

async function upsertEncoded(tx, id, kind, encoded, { attemptId = null, at }) {
  await tx.exec(
    "INSERT INTO pull_request_blobs"
    + " (pull_request_id, kind, attempt_id, encoding, sha256, raw_bytes, stored_bytes, body, updated_at)"
    + " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)"
    + " ON CONFLICT(pull_request_id, kind) DO UPDATE SET attempt_id = excluded.attempt_id,"
    + " encoding = excluded.encoding, sha256 = excluded.sha256, raw_bytes = excluded.raw_bytes,"
    + " stored_bytes = excluded.stored_bytes, body = excluded.body, updated_at = excluded.updated_at",
    [id, kind, attemptId, encoded.encoding, encoded.sha256, encoded.rawBytes, encoded.storedBytes, encoded.body, at],
  );
  await tx.exec(`DELETE FROM ${LEGACY_BLOB_TABLES[kind]} WHERE id = ?`, [id]);
}

/**
 * 塊を書く。 null は「塊を捨てた」 (再審査の初期化) という値なので行として残し、 キーごと無い
 * (undefined) ときだけ行を消す。 往復で記録の形を変えないため。 書き込みのトランザクションで呼ぶ。
 */
export async function writeBlob(tx, id, kind, value, { attemptId = null, at = new Date().toISOString() } = {}) {
  assertKind(kind);
  if (value === undefined) {
    await deleteBlob(tx, id, kind);
    return;
  }
  await upsertEncoded(tx, id, kind, encodeBlob(value), { attemptId, at });
}

/** 1 種類の塊を、 新旧どちらの置き場からも消す。 消した行の数を返す。 */
export async function deleteBlob(tx, id, kind) {
  assertKind(kind);
  const current = await tx.exec("DELETE FROM pull_request_blobs WHERE pull_request_id = ? AND kind = ?", [id, kind]);
  const legacy = await tx.exec(`DELETE FROM ${LEGACY_BLOB_TABLES[kind]} WHERE id = ?`, [id]);
  return current.changes + legacy.changes;
}

/** PR のすべての塊を消す。 消した行の数を返す。 */
export async function deleteAllBlobs(tx, id) {
  let removed = 0;
  for (const kind of KNOWN_KINDS) removed += await deleteBlob(tx, id, kind);
  return removed;
}

/** 塊を 1 つでも持つ PR の id (新旧の置き場をまとめて)。 本文は読まない。 */
export async function pullRequestIdsWithBlobs(db) {
  const ids = new Set();
  for (const row of await db.query("SELECT DISTINCT pull_request_id AS id FROM pull_request_blobs")) ids.add(row.id);
  for (const table of Object.values(LEGACY_BLOB_TABLES)) {
    for (const row of await db.query(`SELECT id FROM ${table}`)) ids.add(row.id);
  }
  return ids;
}

/** その PR が塊を 1 つでも持つか (新旧の置き場をまとめて)。 本文は読まない。 */
export async function hasBlobs(db, id) {
  if (await queryOne(db, "SELECT 1 AS present FROM pull_request_blobs WHERE pull_request_id = ? LIMIT 1", [id])) {
    return true;
  }
  for (const table of Object.values(LEGACY_BLOB_TABLES)) {
    if (await queryOne(db, `SELECT 1 AS present FROM ${table} WHERE id = ?`, [id])) return true;
  }
  return false;
}

/** PR の記録が無くなった塊の行の数。 */
export async function countOrphanBlobs(db) {
  let count = Number((await queryOne(
    db,
    "SELECT count(*) AS count FROM pull_request_blobs WHERE pull_request_id NOT IN (SELECT id FROM pull_requests)",
  )).count);
  for (const table of Object.values(LEGACY_BLOB_TABLES)) {
    count += Number((await queryOne(
      db,
      `SELECT count(*) AS count FROM ${table} WHERE id NOT IN (SELECT id FROM pull_requests)`,
    )).count);
  }
  return count;
}

/** PR の記録が無くなった塊を消す。 消した行の数を返す。 */
export async function deleteOrphanBlobs(tx) {
  let removed = (await tx.exec(
    "DELETE FROM pull_request_blobs WHERE pull_request_id NOT IN (SELECT id FROM pull_requests)",
  )).changes;
  for (const table of Object.values(LEGACY_BLOB_TABLES)) {
    removed += (await tx.exec(`DELETE FROM ${table} WHERE id NOT IN (SELECT id FROM pull_requests)`)).changes;
  }
  return removed;
}

/** 以前の置き場に残っている行の数。 */
export async function countLegacyBlobs(db) {
  let count = 0;
  for (const table of Object.values(LEGACY_BLOB_TABLES)) {
    count += Number((await queryOne(db, `SELECT count(*) AS count FROM ${table}`)).count);
  }
  return count;
}

/** 1 回のトランザクションで移す行の数。 1 行は最大十数 MB ある。 */
export const LEGACY_BLOB_BATCH = 5;

function attemptIdOf(kind, value, pullRequest) {
  if (kind === BLOB_KINDS.REVIEW_REPORT && typeof value?.attemptId === "string" && value.attemptId) {
    return value.attemptId;
  }
  return typeof pullRequest?.jobId === "string" ? pullRequest.jobId : null;
}

/**
 * 以前の置き場の行を、 id の順に最大 `limit` 件だけ新しい置き場へ移す。 本文 (JSON の文字列) は
 * 解析せずにそのまま縮める。 書き込みのトランザクションの中で呼ぶ。
 *
 * @returns 移した行の数 (0 ならこの種類は移し終えた)
 */
export async function convertLegacyBlobBatch(tx, kind, { limit = LEGACY_BLOB_BATCH, at = new Date().toISOString() } = {}) {
  assertKind(kind);
  const table = LEGACY_BLOB_TABLES[kind];
  const rows = await tx.query(`SELECT id, record FROM ${table} ORDER BY id LIMIT ?`, [limit]);
  for (const { id, record } of rows) {
    const owner = await queryOne(tx, "SELECT record FROM pull_requests WHERE id = ?", [id]);
    if (!owner) {
      // 記録の無い塊は移さずに消す (保存期間の掃除で消える行)。
      await tx.exec(`DELETE FROM ${table} WHERE id = ?`, [id]);
      continue;
    }
    const value = JSON.parse(record);
    await upsertEncoded(tx, id, kind, encodeBlobText(record), {
      attemptId: attemptIdOf(kind, value, JSON.parse(owner.record)),
      at,
    });
  }
  return rows.length;
}

/**
 * 以前の置き場の行をすべて移す。 1 バッチを 1 つの書き込みのトランザクションにして、 間で
 * 他のプロセスを通す。 `maxBatches` で 1 回に進める量を区切れる (残りは次の回)。
 *
 * @returns {{ converted: number, remaining: number }}
 */
export async function convertLegacyBlobs(db, { maxBatches = Infinity, now = () => new Date().toISOString() } = {}) {
  let converted = 0;
  let batches = 0;
  for (const kind of KNOWN_KINDS) {
    for (;;) {
      if (batches >= maxBatches) return { converted, remaining: await countLegacyBlobs(db) };
      const moved = await db.transaction((tx) => convertLegacyBlobBatch(tx, kind, { at: now() }));
      batches += 1;
      converted += moved;
      if (moved === 0) break;
    }
  }
  return { converted, remaining: await countLegacyBlobs(db) };
}
