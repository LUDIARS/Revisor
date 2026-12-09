import { createHash } from "node:crypto";
import { readFileSync } from "node:fs";

// Revisor の Postgres の migration の台帳 (設計 §5.6)。
//
// - SQLite には台帳が無く、スキーマは開くたびにコードが整える (src/sqlite-revisor-db.mjs ほか)。
//   SQLite の形は R-4 で凍結し、Postgres は新しい台帳を 1 から始める。 1 番目は SQLite の
//   最終形を写した基準のスキーマ。
// - 台帳の表は `schema_migrations` (Concordia の SQLite の台帳と同じ名前)。 Infra の
//   migrate.mjs には載せず、Revisor が開くときに当てる (src/postgres/migrator.mjs)。
// - 一度当てた migration は書き換えない。 `FROZEN_CHECKSUMS` に各版の checksum を書き、
//   ファイルと違えばテスト (test/postgres-migrations.test.mjs) が落ちる。 当て済みの DB の
//   checksum と違うときは、開くのを断る。
// - 二重書きの期間 (R-8 から切り替えまで) は新しい表・列を足さない。 足すなら SQLite にも同時に足す。

const MIGRATION_FILES = Object.freeze([
  { version: 1, name: "baseline", file: "0001_baseline.sql" },
  { version: 2, name: "pull_request_blobs", file: "0002_pull_request_blobs.sql" },
]);

/** 当て済みの版の checksum (SHA-256、改行を LF にそろえた本文)。 版を足すときは行を足すだけ。 */
export const FROZEN_CHECKSUMS = Object.freeze({
  1: "92cb6dc02cd0e87821f7e1b0eb547299173642c93484a184cb4e76a3cbdd5cff",
  2: "7666eec640466816d2ff8b2cf6692a89877306466490b31608e2490a5d13be6e",
});

/** Windows の checkout (autocrlf) でも同じ本文・同じ checksum になるよう、改行を LF にそろえる。 */
function normalizedText(file) {
  return readFileSync(new URL(`./migrations/${file}`, import.meta.url), "utf8").replace(/\r\n?/g, "\n");
}

function sha256(text) {
  return createHash("sha256").update(text, "utf8").digest("hex");
}

let loaded = null;

/** 版の順の migration。 `{ version, name, sql, checksum }`。 */
export function revisorMigrations() {
  loaded ??= Object.freeze(MIGRATION_FILES.map(({ version, name, file }) => {
    const sql = normalizedText(file);
    return Object.freeze({ version, name, sql, checksum: sha256(sql) });
  }));
  return loaded;
}

/**
 * migration 全体のハッシュ (テスト用のひな形の DB の key に使う)。 版・名前・checksum から作り、
 * どれかが変われば別のひな形になる。 `@ludiars/test-db` の key の形 (英小文字・数字・`_`、40 字まで)。
 */
export function migrationSetKey() {
  const digest = sha256(revisorMigrations()
    .map(({ version, name, checksum }) => `${version}:${name}:${checksum}`)
    .join("\n"));
  return `revisor_${digest.slice(0, 24)}`;
}
