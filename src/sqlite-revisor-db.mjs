import { chmodSync, existsSync, mkdirSync } from "node:fs";
import { dirname, resolve } from "node:path";
import { DatabaseSync } from "node:sqlite";
import { createDbPort, SerialTurns } from "./db-port.mjs";

// Revisor の状態 DB の SQLite (node:sqlite) 版の driver。 口 (`db-port.mjs`) の
// 向こう側にあり、 呼ぶ側はこのファイルを直接使わない (`revisor-db.mjs` の
// `openRevisorDb` を使う)。
//
// node:sqlite は同期の API なので、 1 つの接続をこの口が 1 本ずつ使わせる
// (`singleConnection`)。 プロセスの間の直列化は SQLite のロック (BEGIN IMMEDIATE と
// busy_timeout) が持つ。

// busy_timeout は旧 file lock の待ち上限 (60 秒) を引き継ぐ。
const BUSY_TIMEOUT_MS = 60_000;

const BASE_SCHEMA = Object.freeze([
  "CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)",
  "CREATE TABLE IF NOT EXISTS repositories (id TEXT PRIMARY KEY, record TEXT NOT NULL)",
  "CREATE TABLE IF NOT EXISTS pull_requests (id TEXT PRIMARY KEY, record TEXT NOT NULL)",
  "CREATE TABLE IF NOT EXISTS pull_request_anatomia (id TEXT PRIMARY KEY, record TEXT NOT NULL)",
  "CREATE TABLE IF NOT EXISTS pull_request_review_reports (id TEXT PRIMARY KEY, record TEXT NOT NULL)",
  "CREATE TABLE IF NOT EXISTS jobs (id TEXT PRIMARY KEY, record TEXT NOT NULL)",
  // PR の大きな塊 (解析結果・審査レポート本文) を gzip で縮めて置く (src/pull-request-blobs.mjs)。
  // Postgres の版 2 (src/postgres/migrations/0002_pull_request_blobs.sql) と同じ列。
  `CREATE TABLE IF NOT EXISTS pull_request_blobs (
    pull_request_id TEXT NOT NULL,
    kind TEXT NOT NULL CHECK (kind IN ('anatomia', 'review_report')),
    attempt_id TEXT,
    encoding TEXT NOT NULL CHECK (encoding = 'gzip'),
    sha256 TEXT NOT NULL,
    raw_bytes INTEGER NOT NULL,
    stored_bytes INTEGER NOT NULL,
    body BLOB NOT NULL,
    updated_at TEXT NOT NULL,
    PRIMARY KEY (pull_request_id, kind)
  )`,
]);

// 同じプロセスで同じファイルを開いた口は、 接続が別でも 1 本ずつ通す。
//
// トランザクションの途中で await すると、 同じプロセスの別の接続 (例: PR 記録の口と
// 審査キューの口) が BEGIN IMMEDIATE で書き込みロックを待つことがある。 node:sqlite は
// その待ち (busy_timeout) で JavaScript のスレッドごと止まるので、 先のトランザクションは
// 終われず、 60 秒後に SQLITE_BUSY で落ちる。 同期の API だった頃はトランザクションの
// 途中で他の処理が走らなかったので起きなかった。 プロセスの間は SQLite のロックが直列化する。
const turnsByFile = new Map();

function turnsFor(path) {
  const resolved = resolve(path);
  const key = process.platform === "win32" ? resolved.toLowerCase() : resolved;
  let turns = turnsByFile.get(key);
  if (!turns) {
    turns = new SerialTurns();
    turnsByFile.set(key, turns);
  }
  return turns;
}

// 同じ SQL を何度も prepare しない。 SQL はほぼ固定の文なので、 上限は保険。
const STATEMENT_CACHE_LIMIT = 256;

/**
 * WAL への切り替えを、 併走プロセスが居ても短い上限内で再試行する。
 *
 * journal_mode の変更は一瞬だけ排他アクセスを要求し、 そこは busy_timeout の
 * busy handler を通らないので、 別プロセスが同じ DB を開いているだけで
 * `database is locked` が即座に返る。 DB が未作成の瞬間に複数プロセスが同時に開くと
 * 踏む (実測: 8 プロセス × 8 回で 64 回中 9 回)。 一度 WAL になれば以後は no-op なので、
 * 詰まるのは初回だけ。 排他窓はミリ秒なので短い待ちを繰り返せば足りる。
 */
const WAL_SWITCH_ATTEMPTS = 50;
const WAL_SWITCH_DELAY_MS = 20;

function enableWalMode(database) {
  for (let attempt = 1; ; attempt += 1) {
    try {
      database.exec("PRAGMA journal_mode = WAL");
      return;
    } catch (error) {
      if (attempt >= WAL_SWITCH_ATTEMPTS || !isBusyError(error)) throw error;
      sleepSync(WAL_SWITCH_DELAY_MS);
    }
  }
}

function isBusyError(error) {
  return error?.errcode === 5
    || error?.code === "SQLITE_BUSY"
    || /database is locked|SQLITE_BUSY/i.test(String(error?.message ?? ""));
}

/** 開くのは同期の処理 (node:sqlite) なので Atomics で待つ。 開く一瞬だけの待ち。 */
function sleepSync(milliseconds) {
  Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, milliseconds);
}

// PR の本文・作業ツリーの絶対パス・診断は DB と WAL に入る。旧 JSON と同じく、
// 初回作成時だけ所有者のみが読めるモードへ明示的にそろえる。既存 DB の
// permission repair は、稼働中サービスとの並行アクセスを壊すため行わない。
function secureDatabaseFiles(path) {
  for (const filePath of [path, `${path}-wal`, `${path}-shm`]) {
    if (existsSync(filePath)) chmodSync(filePath, 0o600);
  }
}

/**
 * database を開き、 スキーマを整える。
 *
 * busy_timeout は journal_mode より先に設定しないと、 併走プロセスが居るときの
 * WAL 切り替えが即座に SQLITE_BUSY で落ちる。
 */
function openWritableDatabase(path) {
  mkdirSync(dirname(path), { recursive: true });
  // Permission repair must not run for an existing database. On Windows, the
  // service can keep the DB/WAL open while another CLI process connects; a
  // concurrent chmod then fails with EPERM before SQLite can use its WAL
  // concurrency controls.
  const isNewDatabase = !existsSync(path);
  const database = new DatabaseSync(path);
  try {
    database.exec(`PRAGMA busy_timeout = ${BUSY_TIMEOUT_MS}`);
    enableWalMode(database);
    database.exec("PRAGMA synchronous = NORMAL");
    for (const statement of BASE_SCHEMA) database.exec(statement);
    if (isNewDatabase) secureDatabaseFiles(path);
    return database;
  } catch (error) {
    try {
      database.close();
    } catch {
      // 初期化エラーを優先する。 close は失敗した初期化の best-effort cleanup。
    }
    throw error;
  }
}

class StatementCache {
  #database;
  #statements = new Map();

  constructor(database) {
    this.#database = database;
  }

  get(sql) {
    let statement = this.#statements.get(sql);
    if (!statement) {
      if (this.#statements.size >= STATEMENT_CACHE_LIMIT) this.#statements.clear();
      statement = this.#database.prepare(sql);
      this.#statements.set(sql, statement);
    }
    return statement;
  }

  clear() {
    this.#statements.clear();
  }
}

function createSqliteDriver(database) {
  const statements = new StatementCache(database);
  const query = (sql, params) => statements.get(sql).all(...params);
  const exec = (sql, params) => {
    const { changes } = statements.get(sql).run(...params);
    return { changes: Number(changes) };
  };
  const connection = Object.freeze({
    query,
    exec,
    commit: () => database.exec("COMMIT"),
    rollback: () => database.exec("ROLLBACK"),
  });
  return {
    kind: "sqlite",
    singleConnection: true,
    query,
    exec,
    // 書き込みは先に書き込みロックを取る (BEGIN IMMEDIATE)。 取れない間は busy_timeout
    // の範囲で待つ。 これが旧 file lock の役割を担う (SPEC-DAEMONLESS-PROCESS-LOCKS)。
    begin(mode) {
      // "rows" (行の lock で守る書き込み) も SQLite ではファイル全体の書き込みロックになる。
      database.exec(mode === "read" ? "BEGIN" : "BEGIN IMMEDIATE");
      return connection;
    },
    close() {
      statements.clear();
      database.close();
    },
  };
}

/**
 * SQLite の状態 DB を開いて口を返す。 `readOnly` はスキーマを触らず、 読むだけで開く
 * (pre-push hook などの照会用)。
 *
 * `isolatedReader` は読むだけの口を、 同じファイルの口の順番待ちに並べない。 長く読む口
 * (二重書きの毎晩の比較) が、 同じプロセスの書き込みを読み終わるまで止めないため。 読むだけの接続は
 * 書き込みのロックを待たない (WAL では読み手が書き手を待たない) ので、 上の「スレッドごと止まる」
 * 待ちは起きない。
 */
export async function openSqliteRevisorDb(path, { readOnly = false, limits, clock, isolatedReader = false } = {}) {
  const turns = readOnly && isolatedReader ? new SerialTurns() : turnsFor(path);
  // スキーマを整える文も、 同じプロセスの別の口のトランザクションの途中には割り込ませない。
  const database = await turns.run(() => (readOnly
    ? new DatabaseSync(path, { readOnly: true })
    : openWritableDatabase(path)));
  return createDbPort(createSqliteDriver(database), { limits, clock, turns });
}
