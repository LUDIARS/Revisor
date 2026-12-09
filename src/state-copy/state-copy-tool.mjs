import { closeSync, existsSync, openSync, readSync, rmSync, statSync } from "node:fs";
import { dirname, resolve } from "node:path";
import { dbCredential } from "../db-credentials.mjs";
import { DB_URL_ENV, PostgresTarget, SQLITE_TARGET } from "../db-target.mjs";
import { isLockHeld } from "../file-lock.mjs";
import { JobStore } from "../job-store.mjs";
import { PushHandoffStore } from "../push-handoff-store.mjs";
import { openRevisorDb } from "../revisor-db.mjs";
import { LocalPrStore } from "../state-store.mjs";
import { workerPresencePath } from "../worker-spawn.mjs";
import { copyState, scanSource, StateCopyError, verifyState } from "./copy-engine.mjs";

// 状態 DB の写しの道具 (spec/feature/state-db-copy.md)。 運用者が手で走らせる。 Revisor のサービスも
// コードもこれを呼ばない (scripts/state-retention.mjs と同じ扱い。 db-access-boundary.md)。
//
//   scan     写す前の SQLite を読み、表ごとの件数・ハッシュ・型と NUL の問題を数える (書かない)
//   copy     SQLite → Postgres の作業用の DB へ写す (`--dry-run` は確かめて rollback)
//   verify   写した後に、SQLite と Postgres の件数・ハッシュ・採番を突き合わせる (書かない)
//   reverse  Postgres → 新しい SQLite のファイルへ戻す (`--dry-run` は確かめてファイルを消す)
//
// - 置き場 (`--db` / `--out`) と接続先の DB の名前 (`--target-database` / `--source-database`) は必須。
//   既定の置き場を黙って開かない。
// - 接続 URL はコマンドラインに出さず、env `REVISOR_COPY_DATABASE_URL` から読む。 URL の DB の名前が
//   引数の名前と合わなければ断る。 pg-test のテスト用のロールの URL と、サービスの
//   `REVISOR_DATABASE_URL` と同じ URL も断る (作業用の DB にだけ写す)。
// - 書く操作は `--service-stopped` (サービスを止めた宣言) か `--dry-run` を要る。
// - 出すのは表名・主キー・ハッシュ・件数・問題の code だけ (設計 §4.6)。 値・URL は出さない。

export const COPY_URL_ENV = "REVISOR_COPY_DATABASE_URL";

/** pg-test のテスト用のロール (@ludiars/test-db の TEST_ACCOUNT)。 写しの道具はここへ向けない。 */
export const TEST_CLUSTER_ACCOUNT = "ludiars_test";

/** サービスを止めて走らせるので、トランザクションの上限を長くする (既定は 30 秒)。 */
export const COPY_TRANSACTION_LIMITS = Object.freeze({ maxDurationMs: 6 * 60 * 60_000, maxIdleMs: 10 * 60_000 });

export class StateCopyToolError extends Error {
  constructor(message) {
    super(message);
    this.name = "StateCopyToolError";
  }
}

const USAGE = [
  "usage: node scripts/state-db-copy.mjs <scan|copy|verify|reverse> [options]",
  "  scan    --db <revisor.db>                         count, hash and check the SQLite rows (read only)",
  "  copy    --db <revisor.db> --target-database <name> (--service-stopped | --dry-run)",
  "                                                    copy SQLite into an empty Postgres work database",
  "  verify  --db <revisor.db> --target-database <name> compare the rows, hashes and counters (read only)",
  "  reverse --out <new revisor.db> --source-database <name> (--service-stopped | --dry-run)",
  "                                                    copy Postgres back into a new SQLite file",
  "  --json                                            print JSON",
  `The Postgres URL is read from ${COPY_URL_ENV}; it is never taken from the command line.`,
].join("\n");

const COMMANDS = new Set(["scan", "copy", "verify", "reverse"]);

export function parseStateCopyArgs(args) {
  const [command, ...rest] = args;
  if (!COMMANDS.has(command)) throw new StateCopyToolError(USAGE);
  const options = { command, db: null, out: null, database: null, serviceStopped: false, dryRun: false, json: false };
  for (let index = 0; index < rest.length; index += 1) {
    const argument = rest[index];
    const value = () => {
      const next = rest[index + 1];
      if (next === undefined || next.startsWith("--")) throw new StateCopyToolError(`${argument} needs a value.\n${USAGE}`);
      index += 1;
      return next;
    };
    if (argument === "--db") options.db = resolve(value());
    else if (argument === "--out") options.out = resolve(value());
    else if (argument === "--target-database" || argument === "--source-database") {
      const expected = command === "reverse" ? "--source-database" : "--target-database";
      if (argument !== expected) throw new StateCopyToolError(`${command} takes ${expected}, not ${argument}.\n${USAGE}`);
      options.database = value();
    } else if (argument === "--service-stopped") options.serviceStopped = true;
    else if (argument === "--dry-run") options.dryRun = true;
    else if (argument === "--json") options.json = true;
    else throw new StateCopyToolError(`Unknown option ${argument}.\n${USAGE}`);
  }
  validateOptions(options);
  return options;
}

function validateOptions(options) {
  const { command } = options;
  if (command === "reverse") {
    if (!options.out) throw new StateCopyToolError(`reverse needs --out <new SQLite file>.\n${USAGE}`);
    if (options.db) throw new StateCopyToolError("reverse writes a new file with --out; it does not take --db.");
  } else {
    if (!options.db) throw new StateCopyToolError(`--db is required (the tool never opens a default database).\n${USAGE}`);
    if (options.out) throw new StateCopyToolError(`${command} does not take --out.`);
  }
  if (command !== "scan" && !options.database) {
    const flag = command === "reverse" ? "--source-database" : "--target-database";
    throw new StateCopyToolError(`${command} needs ${flag} <name>: the database named in ${COPY_URL_ENV}.\n${USAGE}`);
  }
  if (command === "scan" && options.database) throw new StateCopyToolError("scan reads the SQLite file only.");
  const writes = command === "copy" || command === "reverse";
  if (!writes && (options.dryRun || options.serviceStopped)) {
    throw new StateCopyToolError(`${command} does not write; it takes neither --dry-run nor --service-stopped.`);
  }
  if (writes && !options.dryRun && !options.serviceStopped) {
    throw new StateCopyToolError(`${command} writes: stop the Revisor service and pass --service-stopped, or pass --dry-run.`);
  }
  if (options.dryRun && options.serviceStopped) {
    throw new StateCopyToolError("Pass either --dry-run or --service-stopped, not both.");
  }
}

function databaseNameOf(url) {
  try {
    return decodeURIComponent(url.pathname.replace(/^\//, ""));
  } catch {
    return "";
  }
}

/**
 * env の接続 URL を、引数の DB の名前と突き合わせてから返す。 誤りの文に URL を出さない。
 * `refusedAccounts` は既定で pg-test のテスト用のロール (テストだけが空にする)。
 */
export function resolveCopyDatabase(env, expectedName, { refusedAccounts = [TEST_CLUSTER_ACCOUNT] } = {}) {
  const url = dbCredential(COPY_URL_ENV, env);
  if (url === null) throw new StateCopyToolError(`${COPY_URL_ENV} is not set. Put the work database's URL there (not on the command line).`);
  let parsed;
  try {
    parsed = new URL(url);
  } catch {
    throw new StateCopyToolError(`${COPY_URL_ENV} is not a valid URL.`);
  }
  if (parsed.protocol !== "postgres:" && parsed.protocol !== "postgresql:") {
    throw new StateCopyToolError(`${COPY_URL_ENV} must be a postgres:// URL.`);
  }
  const name = databaseNameOf(parsed);
  if (name === "") throw new StateCopyToolError(`${COPY_URL_ENV} must name the work database.`);
  if (name !== expectedName) {
    throw new StateCopyToolError(`${COPY_URL_ENV} names a different database than the one given on the command line.`);
  }
  if (refusedAccounts.includes(decodeURIComponent(parsed.username))) {
    throw new StateCopyToolError(`${COPY_URL_ENV} uses the pg-test account; copies of real data go to a pg-local work database only.`);
  }
  if (dbCredential(DB_URL_ENV, env) === url) {
    throw new StateCopyToolError(`${COPY_URL_ENV} is the service's own database (${DB_URL_ENV}); copy into a separate work database.`);
  }
  return new PostgresTarget(url);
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

function assertSqliteSource(path) {
  if (!existsSync(path) || !statSync(path).isFile()) throw new StateCopyToolError("The --db file does not exist.");
  if (!isSqliteFile(path)) throw new StateCopyToolError("The --db file is not a SQLite database.");
}

function assertNoWorker(anchor) {
  if (isLockHeld(workerPresencePath(anchor))) {
    throw new StateCopyToolError("A review worker is running; stop the Revisor service first.");
  }
}

const SQLITE_COMPANIONS = ["", "-wal", "-shm", "-journal"];

function assertNewFile(path) {
  if (SQLITE_COMPANIONS.some((suffix) => existsSync(`${path}${suffix}`))) {
    throw new StateCopyToolError("--out already exists; reverse writes a new file and never overwrites one.");
  }
  if (!existsSync(dirname(path))) throw new StateCopyToolError("The folder for --out does not exist.");
}

function removeSqliteFiles(path) {
  for (const suffix of SQLITE_COMPANIONS) rmSync(`${path}${suffix}`, { force: true });
}

/**
 * 写す先の SQLite をアプリの開き方で作る (表・列・索引・trigger と一回きりの移行の印が揃う)。
 * 旧 JSON の取り込みは、その置き場を作るファイル自身にして黙って読まないようにする。
 */
export async function createSqliteTarget(path) {
  const database = SQLITE_TARGET;
  const pullRequests = new LocalPrStore({ path, database, legacyPath: path });
  const jobs = new JobStore({ path, database, legacyPath: path });
  try {
    await pullRequests.ready();
    await jobs.ready();
    await (await PushHandoffStore.open(path, { database })).close();
  } finally {
    await pullRequests.close();
    await jobs.close();
  }
}

function openSqlite(path, { readOnly }) {
  return openRevisorDb(path, { readOnly, database: SQLITE_TARGET, limits: COPY_TRANSACTION_LIMITS });
}

function openPostgres(anchor, target, { readOnly }) {
  return openRevisorDb(anchor, { readOnly, database: target, limits: COPY_TRANSACTION_LIMITS });
}

async function withDatabases(openers, run) {
  const opened = [];
  try {
    for (const open of openers) opened.push(await open());
    return await run(...opened);
  } finally {
    for (const db of opened.reverse()) await db.close().catch(() => {});
  }
}

async function runScan(options) {
  assertSqliteSource(options.db);
  return withDatabases([() => openSqlite(options.db, { readOnly: true })], (source) => scanSource(source));
}

async function runCopy(options, target) {
  assertSqliteSource(options.db);
  if (!options.dryRun) assertNoWorker(options.db);
  return withDatabases(
    [() => openSqlite(options.db, { readOnly: true }), () => openPostgres(options.db, target, { readOnly: false })],
    (source, destination) => copyState({ source, target: destination, dryRun: options.dryRun }),
  );
}

async function runVerify(options, target) {
  assertSqliteSource(options.db);
  return withDatabases(
    [() => openSqlite(options.db, { readOnly: true }), () => openPostgres(options.db, target, { readOnly: true })],
    (source, destination) => verifyState({ source, target: destination }),
  );
}

async function runReverse(options, sourceTarget) {
  assertNewFile(options.out);
  let keep = false;
  try {
    await createSqliteTarget(options.out);
    const result = await withDatabases(
      [() => openPostgres(options.out, sourceTarget, { readOnly: true }), () => openSqlite(options.out, { readOnly: false })],
      (source, destination) => copyState({ source, target: destination, dryRun: options.dryRun }),
    );
    keep = result.committed;
    return result;
  } finally {
    // 試し実行と、写せなかったときは、作ったファイルを残さない。
    if (!keep) removeSqliteFiles(options.out);
  }
}

/** 結果が「うまくいった」か (終了コードに使う)。 */
export function stateCopySucceeded(command, result) {
  if (command === "scan") return result.issues.total === 0;
  if (command === "verify") return result.issues.total === 0 && result.verification.ok;
  return result.outcome === "copied" || result.outcome === "dry_run_rolled_back";
}

/** 道具の本体。 結果 (表名・主キー・ハッシュ・件数・code だけ) を返す。 */
export async function runStateCopyTool(args, { env = process.env, refusedAccounts } = {}) {
  const options = parseStateCopyArgs(args);
  const postgres = options.command === "scan"
    ? null
    : resolveCopyDatabase(env, options.database, refusedAccounts ? { refusedAccounts } : {});
  let result;
  try {
    if (options.command === "scan") result = await runScan(options);
    else if (options.command === "copy") result = await runCopy(options, postgres);
    else if (options.command === "verify") result = await runVerify(options, postgres);
    else result = await runReverse(options, postgres);
  } catch (error) {
    if (error instanceof StateCopyError) throw new StateCopyToolError(`${error.code}: ${error.message}`);
    throw error;
  }
  return { options, result: { command: options.command, ...result }, ok: stateCopySucceeded(options.command, result) };
}

function lines(value, prefix = "") {
  if (Array.isArray(value)) {
    if (value.length === 0) return [`${prefix.replace(/\.$/, "")}: (none)`];
    return value.flatMap((item, index) => lines(item, `${prefix}${index}.`));
  }
  return Object.entries(value).flatMap(([key, item]) => (item && typeof item === "object"
    ? lines(item, `${prefix}${key}.`)
    : [`${prefix}${key}: ${item}`]));
}

/** 人が読む形 (1 行に 1 つの値)。 */
export function formatStateCopyResult(result) {
  return lines(result).join("\n");
}
