import { getMeta, setMeta } from "../revisor-db.mjs";
import { COUNTERS, PR_LIST_REVISION } from "./copy-schema.mjs";
import { factsFromValues } from "./row-checks.mjs";

// 写す元・写す先の DB ごとの読み書き (spec/feature/state-db-copy.md)。 SQL は口 (`db-port.mjs`) の
// `?` の形で書き、口かトランザクションの口 (`q`) に渡す。 表と列の名前は copy-schema.mjs の
// 固定の表から来る (外からの入力は混ざらない)。
//
// どちらの側も同じ形を持つ:
//   readPage(q, table, after)   主キーの順に、after の後ろの行を pageSize まで `[{ row, facts }]` で返す
//   insertRows(q, table, rows)  行をまとめて入れる
//   countRows(q, table) / nullPrimaryKeys(q, table)
//   readMeta(q)                 meta の全部 (Map)
//   readCounters(q, meta)       採番の「次に渡す番号」
//   writeCounters(q, counters)
//   readPrListRevision(q) / writePrListRevision(q, value)

const MAX_SAFE = Number.MAX_SAFE_INTEGER;

function quote(name) {
  return `"${name}"`;
}

function keysetClause(table, after) {
  const notNull = table.primaryKey.map((name) => `${quote(name)} IS NOT NULL`).join(" AND ");
  if (!after) return { where: `WHERE ${notNull}`, params: [] };
  const columns = table.primaryKey.map(quote);
  const placeholders = table.primaryKey.map(() => "?");
  const comparison = columns.length === 1
    ? `${columns[0]} > ?`
    : `(${columns.join(", ")}) > (${placeholders.join(", ")})`;
  return { where: `WHERE ${notNull} AND ${comparison}`, params: table.primaryKey.map((name) => after[name]) };
}

function orderBy(table) {
  return `ORDER BY ${table.primaryKey.map(quote).join(", ")}`;
}

function insertSql(table, count) {
  const columns = table.columns.map((column) => quote(column.name)).join(", ");
  const row = `(${table.columns.map(() => "?").join(", ")})`;
  return `INSERT INTO ${table.name} (${columns}) VALUES ${Array.from({ length: count }, () => row).join(", ")}`;
}

function insertParams(table, rows, toBytes) {
  return rows.flatMap((row) => table.columns.map((column) => {
    const value = row[column.name] ?? null;
    return column.type === "bytea" && value !== null ? toBytes(value) : value;
  }));
}

const asBuffer = (value) => (Buffer.isBuffer(value) ? value : Buffer.from(value.buffer, value.byteOffset, value.byteLength));

/** 1 回の INSERT に入れる行数。 引数の数 (SQLite 32766、Postgres 65535) より十分小さく。 */
const INSERT_BATCH_ROWS = 50;

async function insertInBatches(q, table, rows, toBytes) {
  for (let start = 0; start < rows.length; start += INSERT_BATCH_ROWS) {
    const batch = rows.slice(start, start + INSERT_BATCH_ROWS);
    await q.exec(insertSql(table, batch.length), insertParams(table, batch, toBytes));
  }
}

async function countRows(q, table) {
  const [row] = await q.query(`SELECT count(*) AS count FROM ${table.name}`);
  return Number(row.count);
}

async function nullPrimaryKeys(q, table) {
  const condition = table.primaryKey.map((name) => `${quote(name)} IS NULL`).join(" OR ");
  const [row] = await q.query(`SELECT count(*) AS count FROM ${table.name} WHERE ${condition}`);
  return Number(row.count);
}

async function readMeta(q) {
  const rows = await q.query("SELECT key, value FROM meta ORDER BY key");
  return new Map(rows.map((row) => [row.key, row.value]));
}

async function readPrListRevision(q) {
  const value = await getMeta(q, PR_LIST_REVISION);
  return value === null ? null : Number.parseInt(value, 10);
}

async function writePrListRevision(q, value) {
  await setMeta(q, PR_LIST_REVISION, value);
}

/** 「次に渡す番号」として使える値か。 */
export function isCounterValue(value) {
  return Number.isSafeInteger(value) && value >= 1;
}

// SQLite: 型の緩さと NUL を DB の側で数える。 node:sqlite は NUL で文字列を切り、安全な整数を
// 超える整数を読むと問い合わせごと失敗するので、値と一緒に事実の列を取る。
function sqliteSelectList(table) {
  return table.columns.flatMap(({ name, type }) => {
    const column = quote(name);
    const facts = [`typeof(${column}) AS ${quote(`${name}__storage`)}`];
    if (type === "text") {
      facts.push(`instr(CAST(${column} AS BLOB), X'00') > 0 AS ${quote(`${name}__nul`)}`);
      facts.push(`length(CAST(${column} AS BLOB)) AS ${quote(`${name}__bytes`)}`);
    }
    if (type === "int4" || type === "int8") {
      const tooLarge = `(typeof(${column}) = 'integer' AND (${column} > ${MAX_SAFE} OR ${column} < -${MAX_SAFE}))`;
      facts.push(`${tooLarge} AS ${quote(`${name}__large`)}`);
      return [`CASE WHEN ${tooLarge} THEN NULL ELSE ${column} END AS ${column}`, ...facts];
    }
    return [column, ...facts];
  }).join(", ");
}

function sqliteRow(table, raw) {
  const row = {};
  const facts = {};
  for (const { name, type } of table.columns) {
    let value = raw[name];
    if (value instanceof Uint8Array && !Buffer.isBuffer(value)) value = asBuffer(value);
    row[name] = value;
    const storage = raw[`${name}__storage`];
    facts[name] = {
      storage,
      ...(type === "text" && storage === "text" ? { hasNul: Boolean(raw[`${name}__nul`]), storedBytes: Number(raw[`${name}__bytes`]) } : {}),
      ...(type === "int4" || type === "int8" ? { tooLarge: Boolean(raw[`${name}__large`]) } : {}),
    };
  }
  return { row, facts };
}

async function sqliteCounters(q, meta) {
  const counters = {};
  for (const { key } of COUNTERS) {
    const stored = meta.get(key);
    // 採番 (takeCounter) は鍵が無ければ 1 から始める。
    counters[key] = stored === undefined ? 1 : Number(stored);
  }
  return counters;
}

export const SQLITE_SIDE = Object.freeze({
  kind: "sqlite",
  async readPage(q, table, after) {
    const { where, params } = keysetClause(table, after);
    const rows = await q.query(
      `SELECT ${sqliteSelectList(table)} FROM ${table.name} ${where} ${orderBy(table)} LIMIT ${table.pageSize}`,
      params,
    );
    return rows.map((raw) => sqliteRow(table, raw));
  },
  insertRows: (q, table, rows) => insertInBatches(q, table, rows, (value) => value),
  countRows,
  nullPrimaryKeys,
  readMeta,
  readCounters: sqliteCounters,
  async writeCounters(q, counters) {
    for (const { key } of COUNTERS) await setMeta(q, key, counters[key]);
  },
  readPrListRevision,
  writePrListRevision,
  /** 開いた SQLite の表と列の名前。 無い表は null。 */
  async describeTable(q, name) {
    const columns = await q.query(`PRAGMA table_info(${quote(name)})`);
    return columns.length === 0 ? null : columns.map((column) => column.name);
  },
});

async function sequenceState(q, sequence) {
  // 名前は copy-schema.mjs の固定の表から来る。
  const [row] = await q.query(`SELECT last_value, is_called FROM ${sequence}`);
  return { lastValue: Number(row.last_value), isCalled: Boolean(row.is_called) };
}

export const POSTGRES_SIDE = Object.freeze({
  kind: "postgres",
  async readPage(q, table, after) {
    const { where, params } = keysetClause(table, after);
    const columns = table.columns.map((column) => quote(column.name)).join(", ");
    const rows = await q.query(`SELECT ${columns} FROM ${table.name} ${where} ${orderBy(table)} LIMIT ${table.pageSize}`, params);
    return rows.map((raw) => {
      const row = Object.fromEntries(table.columns.map((column) => [column.name, raw[column.name] ?? null]));
      return { row, facts: factsFromValues(table, row) };
    });
  },
  insertRows: (q, table, rows) => insertInBatches(q, table, rows, asBuffer),
  countRows,
  nullPrimaryKeys,
  readMeta,
  async readCounters(q) {
    const counters = {};
    for (const { key, sequence } of COUNTERS) {
      const { lastValue, isCalled } = await sequenceState(q, sequence);
      counters[key] = isCalled ? lastValue + 1 : lastValue;
    }
    return counters;
  },
  async writeCounters(q, counters) {
    // setval はトランザクションを rollback しても戻らない (Postgres の決まり)。 試し実行は
    // 呼ぶ側が前の状態へ戻す (readSequenceStates / restoreSequenceStates)。
    for (const { key, sequence } of COUNTERS) await q.query(`SELECT setval('${sequence}', ?, false)`, [counters[key]]);
  },
  async readSequenceStates(q) {
    const states = {};
    for (const { sequence } of COUNTERS) states[sequence] = await sequenceState(q, sequence);
    return states;
  },
  async restoreSequenceStates(q, states) {
    for (const { sequence } of COUNTERS) {
      const { lastValue, isCalled } = states[sequence];
      await q.query(`SELECT setval('${sequence}', ?, ${isCalled ? "true" : "false"})`, [lastValue]);
    }
  },
  readPrListRevision,
  writePrListRevision,
});

export function sideFor(db) {
  return db.kind === "postgres" ? POSTGRES_SIDE : SQLITE_SIDE;
}

