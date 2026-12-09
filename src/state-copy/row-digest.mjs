import { createHash } from "node:crypto";

// 行と表のハッシュ (spec/feature/state-db-copy.md の SPEC-STATE-DB-COPY-DIGEST)。
//
// 写す元と写す先で同じ値になるよう、列の型から決めた形で値を並べてハッシュを取る。 driver ごとの
// 違い (SQLite の BLOB は Uint8Array、Postgres の bytea は Buffer など) はここで吸収する。
// 報告に出すのは主キーとハッシュだけで、値は出さない (設計 §4.6)。

const NULL_TAG = Buffer.from([0]);

function encodeValue(hash, type, value) {
  if (value === null || value === undefined) {
    hash.update(NULL_TAG);
    return;
  }
  if (type === "bytea") {
    const bytes = value instanceof Uint8Array ? value : Buffer.from(String(value), "utf8");
    hash.update(`B${bytes.byteLength}:`);
    hash.update(bytes);
    return;
  }
  if (type === "int4" || type === "int8") {
    // 整数でない値 (SQLite の REAL など) は型の不一致として別に報告する。 ハッシュは形を変えて取る。
    hash.update(Number.isInteger(value) ? `I${value};` : `R${String(value)};`);
    return;
  }
  const text = String(value);
  hash.update(`T${Buffer.byteLength(text, "utf8")}:`);
  hash.update(text, "utf8");
}

/** 1 行のハッシュ (SHA-256 の 16 進)。 */
export function rowDigest(table, row) {
  const hash = createHash("sha256");
  hash.update(`${table.name}\n`);
  for (const column of table.columns) encodeValue(hash, column.type, row[column.name]);
  return hash.digest("hex");
}

/** 報告に出す主キーの形。 1 列ならその値、複数列なら値を `/` でつなぐ。 */
export function primaryKeyLabel(table, row) {
  return table.primaryKey.map((name) => String(row[name])).join("/");
}

/** 並べ替えと突き合わせに使う主キー (列の値の JSON)。 */
export function primaryKeyId(table, row) {
  return JSON.stringify(table.primaryKey.map((name) => row[name]));
}

/** 表 1 つ分の行のハッシュを集める。 */
export class TableDigest {
  #rows = new Map();

  constructor(table) {
    this.table = table;
  }

  add(row) {
    const key = primaryKeyId(this.table, row);
    this.#rows.set(key, { label: primaryKeyLabel(this.table, row), digest: rowDigest(this.table, row) });
  }

  get rows() {
    return this.#rows.size;
  }

  entries() {
    return this.#rows;
  }

  /** 表のハッシュ: 主キーのバイト順に「主キー + 行のハッシュ」を並べた SHA-256。 並べ方は DB に頼らない。 */
  digest() {
    const keys = [...this.#rows.keys()].sort((left, right) => Buffer.compare(Buffer.from(left), Buffer.from(right)));
    const hash = createHash("sha256");
    for (const key of keys) hash.update(`${key}\t${this.#rows.get(key).digest}\n`);
    return hash.digest("hex");
  }
}

/**
 * 写す元と写す先の表の突き合わせ。 ずれた行は主キーとハッシュだけで返す。
 * code: `missing_in_target` / `unexpected_in_target` / `digest_differs`
 */
export function compareTableDigests(source, target) {
  const mismatches = [];
  const targetRows = target.entries();
  for (const [key, entry] of source.entries()) {
    const other = targetRows.get(key);
    if (!other) {
      mismatches.push({ table: source.table.name, primaryKey: entry.label, code: "missing_in_target", sourceDigest: entry.digest, targetDigest: null });
    } else if (other.digest !== entry.digest) {
      mismatches.push({ table: source.table.name, primaryKey: entry.label, code: "digest_differs", sourceDigest: entry.digest, targetDigest: other.digest });
    }
  }
  const sourceRows = source.entries();
  for (const [key, entry] of targetRows) {
    if (!sourceRows.has(key)) {
      mismatches.push({ table: source.table.name, primaryKey: entry.label, code: "unexpected_in_target", sourceDigest: null, targetDigest: entry.digest });
    }
  }
  return mismatches;
}
