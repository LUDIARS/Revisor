import { COPY_TABLES, COUNTERS, metaKeyRole, SQLITE_SHAPE_MARKERS } from "./copy-schema.mjs";
import { isCounterValue, sideFor } from "./copy-sides.mjs";
import { checkRow, IssueLog } from "./row-checks.mjs";
import { compareTableDigests, primaryKeyLabel, TableDigest } from "./row-digest.mjs";

// 状態 DB の写しの芯 (spec/feature/state-db-copy.md)。 写す元と写す先の口 (`db-port.mjs`) を受け、
// どちらの向き (SQLite → Postgres、Postgres → SQLite) も同じ手順で写す:
//
//   1. 写す元を 1 つのスナップショットで読み、行ごとのハッシュと値の検査 (型・NUL) を取る。
//      問題が 1 件でもあれば、写す先に何も書かずに止める。
//   2. 写す先の 1 つの書き込みトランザクションで: 空であることを確かめ、写す元をもう一度読みながら
//      写し (1 と同じ行か確かめる)、採番と PR 一覧の版を合わせ、写した先を読み直して突き合わせる。
//      ずれがあれば rollback。 試し実行は全部通っても rollback する。
//
// 結果に出すのは表名・主キー・ハッシュ・件数・問題の code だけ (設計 §4.6)。

const MISMATCH_LIMIT = 100;

/** 写しを断った・止めた理由。 code で区別し、文に値を含めない。 */
export class StateCopyError extends Error {
  constructor(code, message) {
    super(message);
    this.name = "StateCopyError";
    this.code = code;
  }
}

class Rollback extends Error {
  constructor(reason) {
    super(reason);
    this.reason = reason;
  }
}

function metaIssue(key, code) {
  return { table: "meta", column: "key", primaryKey: key, code };
}

async function shapeIssues(q, side) {
  const issues = [];
  const meta = await side.describeTable(q, "meta");
  if (!meta) issues.push({ table: "meta", column: null, primaryKey: null, code: "missing_table" });
  for (const table of COPY_TABLES) {
    const present = await side.describeTable(q, table.name);
    if (!present) {
      issues.push({ table: table.name, column: null, primaryKey: null, code: "missing_table" });
      continue;
    }
    const expected = table.columns.map((column) => column.name);
    for (const name of expected.filter((column) => !present.includes(column))) {
      issues.push({ table: table.name, column: name, primaryKey: null, code: "missing_column" });
    }
    for (const name of present.filter((column) => !expected.includes(column))) {
      issues.push({ table: table.name, column: name, primaryKey: null, code: "unexpected_column" });
    }
  }
  return issues;
}

function metaIssues(meta, { requireSqliteShape }) {
  const issues = [];
  for (const key of meta.keys()) {
    if (metaKeyRole(key) === null) issues.push(metaIssue(key, "unknown_meta_key"));
  }
  if (requireSqliteShape) {
    for (const [key, expected] of Object.entries(SQLITE_SHAPE_MARKERS)) {
      const value = meta.get(key);
      if (value === undefined || (expected !== null && value !== expected)) issues.push(metaIssue(key, "sqlite_migration_pending"));
    }
  }
  return issues;
}

function counterIssues(counters, maxima) {
  const issues = [];
  for (const { key } of COUNTERS) {
    if (!isCounterValue(counters[key])) issues.push(metaIssue(key, "invalid_counter"));
    else if (maxima[key] !== null && counters[key] <= maxima[key]) issues.push(metaIssue(key, "counter_behind"));
  }
  return issues;
}

/** 採番より前に使われた番号の最大 (写す前の確かめ)。 */
function trackMaxima(maxima, table, row) {
  if (table.name === "pull_requests") {
    let number = null;
    try {
      number = JSON.parse(row.record)?.number ?? null;
    } catch {
      // 読めない記録は型の検査の対象ではない (text のまま写る)。 番号の確かめから外す。
    }
    if (Number.isSafeInteger(number)) maxima[COUNTERS[0].key] = Math.max(maxima[COUNTERS[0].key] ?? 0, number);
  }
  if (table.name === "jobs" && Number.isSafeInteger(row.fast_lane_sequence)) {
    maxima[COUNTERS[1].key] = Math.max(maxima[COUNTERS[1].key] ?? 0, row.fast_lane_sequence);
  }
}

/** 表を主キーの順に頁ごとに読む。 */
async function* readTable(q, side, table) {
  let after = null;
  for (;;) {
    const page = await side.readPage(q, table, after);
    for (const entry of page) yield entry;
    if (page.length < table.pageSize) return;
    after = page[page.length - 1].row;
  }
}

/**
 * 1 つの DB を読み、表ごとのハッシュ・問題・meta・採番を返す。 書かない。
 * `requireSqliteShape`: 写す元の SQLite に、表と列の形と一回きりの移行の印を求める。
 * `withMetaChecks`: meta の鍵と採番を確かめる (写す先を読み直すときは、写した値そのものを比べるので外す)。
 */
export async function scanState(q, side, { requireSqliteShape = false, withMetaChecks = true } = {}) {
  const issues = new IssueLog();
  const tables = new Map();
  if (requireSqliteShape) {
    const shape = await shapeIssues(q, side);
    issues.add(shape);
    if (shape.length > 0) return { tables, issues, meta: new Map(), counters: {}, prListRevision: null };
  }
  const maxima = Object.fromEntries(COUNTERS.map(({ key }) => [key, null]));
  for (const table of COPY_TABLES) {
    const digest = new TableDigest(table);
    for await (const { row, facts } of readTable(q, side, table)) {
      issues.add(checkRow(table, row, facts));
      if (requireSqliteShape && table.name === "jobs" && row.status === null) {
        // 列が空の job は、SQLite のアプリが開いたときに埋める行 (job-columns.mjs)。
        issues.add([{ table: table.name, column: "status", primaryKey: primaryKeyLabel(table, row), code: "sqlite_migration_pending" }]);
      }
      digest.add(row);
      trackMaxima(maxima, table, row);
    }
    const nullKeys = await side.nullPrimaryKeys(q, table);
    issues.add(Array.from({ length: nullKeys }, () => ({ table: table.name, column: table.primaryKey.join("/"), primaryKey: null, code: "not_null" })));
    if (await side.countRows(q, table) !== digest.rows + nullKeys) {
      issues.add([{ table: table.name, column: null, primaryKey: null, code: "unread_rows" }]);
    }
    tables.set(table.name, digest);
  }
  const meta = await side.readMeta(q);
  const counters = await side.readCounters(q, meta);
  if (withMetaChecks) {
    issues.add(metaIssues(meta, { requireSqliteShape }));
    issues.add(counterIssues(counters, maxima));
  }
  return { tables, issues, meta, counters, prListRevision: await side.readPrListRevision(q) };
}

function tableSummary(scan) {
  return Object.fromEntries([...scan.tables].map(([name, digest]) => [name, { rows: digest.rows, digest: digest.digest() }]));
}

/** meta の鍵をどう扱ったか (鍵の名前だけ)。 */
function metaPlan(meta) {
  const plan = { counters: [], prListRevision: [], notCopied: [] };
  for (const key of meta.keys()) {
    const role = metaKeyRole(key);
    if (role === "counter") plan.counters.push(key);
    else if (role === "pr_list_revision") plan.prListRevision.push(key);
    else plan.notCopied.push(key);
  }
  return plan;
}

/** 写す元と写す先の読み取りの突き合わせ。 */
export function compareScans(source, target) {
  const mismatches = [];
  const tables = {};
  for (const [name, sourceDigest] of source.tables) {
    const targetDigest = target.tables.get(name);
    const sourceHash = sourceDigest.digest();
    const targetHash = targetDigest?.digest() ?? null;
    tables[name] = {
      sourceRows: sourceDigest.rows,
      targetRows: targetDigest?.rows ?? null,
      sourceDigest: sourceHash,
      targetDigest: targetHash,
      match: sourceHash === targetHash && sourceDigest.rows === targetDigest?.rows,
    };
    if (targetDigest) mismatches.push(...compareTableDigests(sourceDigest, targetDigest));
  }
  const counters = Object.fromEntries(COUNTERS.map(({ key }) => [key, {
    source: source.counters[key] ?? null,
    target: target.counters[key] ?? null,
    match: source.counters[key] === target.counters[key],
  }]));
  const ok = Object.values(tables).every((table) => table.match)
    && mismatches.length === 0
    && Object.values(counters).every((counter) => counter.match);
  return {
    ok,
    tables,
    counters,
    mismatches: mismatches.slice(0, MISMATCH_LIMIT),
    mismatchTotal: mismatches.length,
  };
}

async function assertEmptyTarget(q, side) {
  const occupied = [];
  for (const table of COPY_TABLES) {
    if (await side.countRows(q, table) > 0) occupied.push(table.name);
  }
  if (occupied.length > 0) {
    throw new StateCopyError(
      "target_not_empty",
      `The copy target already has rows in: ${occupied.join(", ")}. Copy only into an empty work database.`,
    );
  }
}

/** 写す元を読みながら写す先へ入れる。 写した行のハッシュを返す (1 回目の読みと同じかを確かめる)。 */
async function copyRows(sourceQ, sourceSide, targetQ, targetSide) {
  const copied = new Map();
  for (const table of COPY_TABLES) {
    const digest = new TableDigest(table);
    let batch = [];
    for await (const { row } of readTable(sourceQ, sourceSide, table)) {
      digest.add(row);
      batch.push(row);
      if (batch.length >= table.pageSize) {
        await targetSide.insertRows(targetQ, table, batch);
        batch = [];
      }
    }
    if (batch.length > 0) await targetSide.insertRows(targetQ, table, batch);
    copied.set(table.name, digest);
  }
  return copied;
}

function readSnapshot(db, run) {
  return db.transaction(run, { mode: "read" });
}

/**
 * 写す。 `source` と `target` は口 (`openRevisorDb` が返すもの)。 `requireSqliteShape` は写す元が
 * SQLite のとき true にする。 `dryRun` は全部を確かめてから rollback する。
 */
export async function copyState({ source, target, dryRun = false, requireSqliteShape = source.kind === "sqlite" }) {
  const sourceSide = sideFor(source);
  const targetSide = sideFor(target);
  const scan = await readSnapshot(source, (q) => scanState(q, sourceSide, { requireSqliteShape }));
  const result = {
    direction: `${source.kind}-to-${target.kind}`,
    dryRun,
    committed: false,
    outcome: null,
    source: { tables: tableSummary(scan), counters: scan.counters, prListRevision: scan.prListRevision },
    issues: scan.issues.toJSON(),
    meta: metaPlan(scan.meta),
    verification: null,
  };
  if (scan.issues.total > 0) return { ...result, outcome: "refused_source_issues" };

  const sequenceStates = targetSide.readSequenceStates
    ? await readSnapshot(target, (q) => targetSide.readSequenceStates(q))
    : null;
  try {
    await target.transaction(async (q) => {
      await assertEmptyTarget(q, targetSide);
      const copied = await readSnapshot(source, (sourceQ) => copyRows(sourceQ, sourceSide, q, targetSide));
      const drift = compareScans(scan, { tables: copied, counters: scan.counters });
      if (!drift.ok) {
        result.verification = drift;
        throw new Rollback("source_changed");
      }
      await targetSide.writeCounters(q, scan.counters);
      const revision = Math.max(scan.prListRevision ?? 0, await targetSide.readPrListRevision(q) ?? 0) + 1;
      await targetSide.writePrListRevision(q, revision);
      result.target = { prListRevision: revision };
      const targetScan = await scanState(q, targetSide, { withMetaChecks: false });
      result.verification = compareScans(scan, targetScan);
      if (!result.verification.ok) throw new Rollback("verification_failed");
      if (dryRun) throw new Rollback("dry_run");
    });
    result.committed = true;
    result.outcome = "copied";
  } catch (error) {
    if (!(error instanceof Rollback)) throw error;
    result.outcome = error.reason === "dry_run" ? "dry_run_rolled_back" : error.reason;
  } finally {
    // setval は rollback で戻らないので、写さなかったときは前の状態へ戻す。
    if (!result.committed && sequenceStates) {
      await target.transaction((q) => targetSide.restoreSequenceStates(q, sequenceStates));
    }
  }
  return result;
}

/** 写した後の確かめ。 どちらにも書かない。 */
export async function verifyState({ source, target, requireSqliteShape = source.kind === "sqlite" }) {
  const scan = await readSnapshot(source, (q) => scanState(q, sideFor(source), { requireSqliteShape }));
  const targetScan = await readSnapshot(target, (q) => scanState(q, sideFor(target), { withMetaChecks: false }));
  return {
    direction: `${source.kind}-to-${target.kind}`,
    source: { tables: tableSummary(scan), counters: scan.counters, prListRevision: scan.prListRevision },
    target: { prListRevision: targetScan.prListRevision },
    issues: scan.issues.toJSON(),
    verification: compareScans(scan, targetScan),
  };
}

/** 写す元だけを読む (写す前の数・ハッシュ・問題)。 */
export async function scanSource(source, { requireSqliteShape = source.kind === "sqlite" } = {}) {
  const scan = await readSnapshot(source, (q) => scanState(q, sideFor(source), { requireSqliteShape }));
  return {
    kind: source.kind,
    tables: tableSummary(scan),
    counters: scan.counters,
    prListRevision: scan.prListRevision,
    issues: scan.issues.toJSON(),
    meta: metaPlan(scan.meta),
  };
}
