import { closeSync, existsSync, openSync, readSync, statSync } from "node:fs";
import { resolve } from "node:path";
import { queryOne } from "../db-port.mjs";
import { primaryKind, resolveDbTarget } from "../db-target.mjs";
import { isLockHeld } from "../file-lock.mjs";
import { LEGACY_BLOB_TABLES } from "../pull-request-blobs.mjs";
import { isSqliteDb, openRevisorDb } from "../revisor-db.mjs";
import { workerPresencePath } from "../worker-spawn.mjs";
import { rotateIdleWorkerLog } from "./retention-schedule.mjs";
import { applyRetention, planRetention, prepareStateForRetention } from "./retention-sweep.mjs";

// 運用者が手で走らせる、既存の状態 DB への保存期間の当て方 (spec/feature/state-retention.md の
// SPEC-STATE-RETENTION-EXISTING-DB)。 サービスも Revisor のコードも、これを自動では呼ばない。
//
//   report  何が消える・移るかと、表の大きさを数える。 書かない (SQLite は読み取り専用で開く)。
//   apply   保存期間を当て、以前の置き場の塊を全部縮めて移す。 サービスを止めてから。
//   vacuum  SQLite のファイルを縮める (VACUUM)。 サービスを止め、バックアップを取ってから。
//
// 出すのは数と大きさだけ。 本文・PR の id・識別子・接続 URL は出さない。 DB のパスは必ず
// 引数で受ける (既定の置き場を黙って開かない)。

export class RetentionToolError extends Error {
  constructor(message) {
    super(message);
    this.name = "RetentionToolError";
  }
}

const USAGE = [
  "usage: node scripts/state-retention.mjs <report|apply|vacuum> --db <revisor.db> [options]",
  "  report                       count what the retention would remove and the table sizes (read only)",
  "  apply  --service-stopped     apply the retention and move every legacy blob to the compressed table",
  "  vacuum --service-stopped --backup <copy of revisor.db>",
  "                               compact the SQLite file (VACUUM); never run by Revisor itself",
  "  --now <ISO time>             evaluate the retention at this time (default: now)",
  "  --json                       print JSON",
].join("\n");

export function parseRetentionToolArgs(args) {
  const [command, ...rest] = args;
  if (!["report", "apply", "vacuum"].includes(command)) throw new RetentionToolError(USAGE);
  const options = { command, db: null, serviceStopped: false, backup: null, now: null, json: false };
  for (let index = 0; index < rest.length; index += 1) {
    const argument = rest[index];
    const value = () => {
      const next = rest[index + 1];
      if (next === undefined || next.startsWith("--")) throw new RetentionToolError(`${argument} needs a value.\n${USAGE}`);
      index += 1;
      return next;
    };
    if (argument === "--db") options.db = resolve(value());
    else if (argument === "--backup") options.backup = resolve(value());
    else if (argument === "--now") options.now = value();
    else if (argument === "--service-stopped") options.serviceStopped = true;
    else if (argument === "--json") options.json = true;
    else throw new RetentionToolError(`Unknown option ${argument}.\n${USAGE}`);
  }
  if (!options.db) throw new RetentionToolError(`--db is required (the tool never opens a default database).\n${USAGE}`);
  if (options.now !== null && !Number.isFinite(Date.parse(options.now))) {
    throw new RetentionToolError("--now must be an ISO time.");
  }
  if (options.command !== "report" && !options.serviceStopped) {
    throw new RetentionToolError(`${options.command} changes the database: stop the Revisor service, then pass --service-stopped.`);
  }
  if (options.command === "vacuum" && !options.backup) {
    throw new RetentionToolError("vacuum needs --backup <file>: take a copy of the stopped database first.");
  }
  return options;
}

function fileSize(path) {
  return statSync(path, { throwIfNoEntry: false })?.size ?? 0;
}

function isSqliteFile(path) {
  const fd = openSync(path, "r");
  try {
    const header = Buffer.alloc(15);
    return readSync(fd, header, 0, header.length, 0) === header.length && header.toString("latin1") === "SQLite format 3";
  } finally {
    closeSync(fd);
  }
}

function assertNoWorker(db) {
  if (isLockHeld(workerPresencePath(db))) {
    throw new RetentionToolError("A review worker is running; stop the Revisor service first.");
  }
}

// 古い版の DB には新しい表がまだ無い。 読み取り専用の口でも、同じ形の一時表を置けば同じ問い合わせで
// 数えられる (一時表は接続を閉じると消え、DB のファイルには書かない)。
const READ_ONLY_SHAPES = Object.freeze({
  pull_request_blobs: "CREATE TEMP TABLE pull_request_blobs (pull_request_id TEXT, kind TEXT, attempt_id TEXT,"
    + " encoding TEXT, sha256 TEXT, raw_bytes INTEGER, stored_bytes INTEGER, body BLOB, updated_at TEXT)",
  push_handoffs: "CREATE TEMP TABLE push_handoffs (id TEXT, digest TEXT, document TEXT, session_id TEXT,"
    + " status TEXT, detail TEXT, updated_at TEXT)",
  job_previous_reviews: "CREATE TEMP TABLE job_previous_reviews (job_id TEXT, local_pr_id TEXT, attempt_id TEXT,"
    + " created_at TEXT, record TEXT)",
  ...Object.fromEntries(Object.values(LEGACY_BLOB_TABLES)
    .map((table) => [table, `CREATE TEMP TABLE ${table} (id TEXT, record TEXT)`])),
});

async function fillMissingShapes(db) {
  for (const [table, statement] of Object.entries(READ_ONLY_SHAPES)) {
    const present = await queryOne(db, "SELECT 1 AS present FROM sqlite_master WHERE type = 'table' AND name = ?", [table]);
    if (!present) await db.exec(statement);
  }
}

async function tableSizes(db) {
  const sizes = {};
  for (const table of ["pull_requests", "jobs", "job_previous_reviews", "push_handoffs", ...Object.values(LEGACY_BLOB_TABLES)]) {
    const column = table === "push_handoffs" ? "document" : "record";
    const row = await queryOne(db, `SELECT count(*) AS count, COALESCE(sum(length(${column})), 0) AS bytes FROM ${table}`);
    sizes[table] = { rows: Number(row.count), bytes: Number(row.bytes) };
  }
  const blobs = await queryOne(db, "SELECT count(*) AS count, COALESCE(sum(stored_bytes), 0) AS stored,"
    + " COALESCE(sum(raw_bytes), 0) AS raw FROM pull_request_blobs");
  sizes.pull_request_blobs = { rows: Number(blobs.count), bytes: Number(blobs.stored), rawBytes: Number(blobs.raw) };
  return sizes;
}

async function sqliteFileReport(db, path) {
  const pageSize = Number((await queryOne(db, "PRAGMA page_size")).page_size);
  const freePages = Number((await queryOne(db, "PRAGMA freelist_count")).freelist_count);
  return { fileBytes: fileSize(path), walBytes: fileSize(`${path}-wal`), freeBytes: pageSize * freePages };
}

async function report(options, database, nowMs) {
  const sqlite = primaryKind(database) === "sqlite";
  if (sqlite && !existsSync(options.db)) throw new RetentionToolError("The database file does not exist.");
  const db = await openRevisorDb(options.db, { database, readOnly: true });
  try {
    if (isSqliteDb(db)) await fillMissingShapes(db);
    const { cutoffs, ...plan } = await planRetention(db, { nowMs });
    return {
      command: "report",
      at: new Date(nowMs).toISOString(),
      cutoffs,
      wouldRemove: plan,
      tables: await tableSizes(db),
      ...(isSqliteDb(db) ? { file: await sqliteFileReport(db, options.db) } : {}),
    };
  } finally {
    await db.close();
  }
}

async function apply(options, database, nowMs) {
  assertNoWorker(options.db);
  if (primaryKind(database) === "sqlite" && !existsSync(options.db)) throw new RetentionToolError("The database file does not exist.");
  // 二重書きの間は、消すのも両方に当てる (spec/feature/state-db-dual-write.md)。
  await prepareStateForRetention({ path: options.db, database });
  const db = await openRevisorDb(options.db, { database });
  try {
    const result = await applyRetention(db, { nowMs });
    const workerLog = rotateIdleWorkerLog(options.db, nowMs);
    return {
      command: "apply",
      at: new Date(nowMs).toISOString(),
      removed: result,
      workerLogRotated: workerLog.rotated,
      tables: await tableSizes(db),
      ...(isSqliteDb(db) ? { file: await sqliteFileReport(db, options.db) } : {}),
    };
  } finally {
    await db.close();
  }
}

async function vacuum(options, database) {
  if (database.kind === "dual") {
    throw new RetentionToolError("vacuum is refused while dual write is configured; unset REVISOR_DB_DUAL_WRITE for this stopped-service run.");
  }
  if (database.kind !== "sqlite") {
    throw new RetentionToolError("vacuum is for the SQLite file only; Postgres is compacted by its own nightly procedure.");
  }
  assertNoWorker(options.db);
  if (!existsSync(options.db)) throw new RetentionToolError("The database file does not exist.");
  if (options.backup === options.db || options.backup.startsWith(`${options.db}-`)) {
    throw new RetentionToolError("--backup must be a separate copy, not the database or its WAL.");
  }
  if (!existsSync(options.backup) || fileSize(options.backup) === 0 || !isSqliteFile(options.backup)) {
    throw new RetentionToolError("--backup is not a SQLite copy of the database; take the backup first.");
  }
  const db = await openRevisorDb(options.db, { database });
  try {
    const before = await sqliteFileReport(db, options.db);
    await db.query("PRAGMA wal_checkpoint(TRUNCATE)");
    await db.exec("VACUUM");
    await db.query("PRAGMA wal_checkpoint(TRUNCATE)");
    return { command: "vacuum", before, after: await sqliteFileReport(db, options.db) };
  } finally {
    await db.close();
  }
}

/** 道具の本体。 結果 (数と大きさだけ) を返す。 */
export async function runRetentionTool(args, { env = process.env, now = Date.now } = {}) {
  const options = parseRetentionToolArgs(args);
  const database = resolveDbTarget(env);
  const nowMs = options.now === null ? now() : Date.parse(options.now);
  const result = options.command === "report"
    ? await report(options, database, nowMs)
    : options.command === "apply"
      ? await apply(options, database, nowMs)
      : await vacuum(options, database);
  return { options, result };
}

function lines(value, prefix = "") {
  return Object.entries(value).flatMap(([key, item]) => (item && typeof item === "object"
    ? lines(item, `${prefix}${key}.`)
    : [`${prefix}${key}: ${item}`]));
}

/** 人が読む形 (1 行に 1 つの数)。 */
export function formatRetentionResult(result) {
  return lines(result).join("\n");
}
