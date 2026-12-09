import { primaryKeyLabel } from "./row-digest.mjs";

// 写す前の値の検査 (spec/feature/state-db-copy.md の SPEC-STATE-DB-COPY-CHECKS)。
//
// SQLite は列の型が緩く、Postgres は text に NUL を入れられない。 写す前に 1 行ずつ確かめ、
// 合わない値を「表・列・主キー・code」だけで報告する (値は出さない。 設計 §4.6)。 1 件でもあれば
// 写さない。
//
// 列ごとの「事実」(facts) は読む側 (copy-sides.mjs) が DB から取る:
//   storage      SQLite の typeof() (`text` / `integer` / `real` / `blob` / `null`)
//   hasNul       保存されたバイト列に NUL がある (node:sqlite は NUL で文字列を切るので、DB で数える)
//   storedBytes  保存されたバイト数 (読んだ文字列の UTF-8 の長さと違えば、壊れた UTF-8 か NUL)
//   tooLarge     JavaScript の安全な整数に収まらない整数 (値は読まずに null で受ける)

const INT4_MIN = -(2 ** 31);
const INT4_MAX = 2 ** 31 - 1;

export const ISSUE_CODES = Object.freeze([
  "not_null",
  "type_mismatch",
  "nul_character",
  "invalid_utf8",
  "invalid_unicode",
  "out_of_range",
]);

function textIssue(value, fact) {
  if (fact.storage !== "text") return "type_mismatch";
  if (fact.hasNul) return "nul_character";
  if (fact.storedBytes !== undefined && fact.storedBytes !== Buffer.byteLength(value, "utf8")) return "invalid_utf8";
  if (!value.isWellFormed()) return "invalid_unicode";
  return null;
}

function integerIssue(type, value, fact) {
  if (fact.storage !== "integer") return "type_mismatch";
  if (fact.tooLarge || !Number.isSafeInteger(value)) return "out_of_range";
  if (type === "int4" && (value < INT4_MIN || value > INT4_MAX)) return "out_of_range";
  return null;
}

function columnIssue(column, value, fact) {
  if (fact.storage === "null") return column.nullable ? null : "not_null";
  if (column.type === "text") return textIssue(value, fact);
  if (column.type === "int4" || column.type === "int8") return integerIssue(column.type, value, fact);
  if (column.type === "bytea") return fact.storage === "blob" ? null : "type_mismatch";
  throw new TypeError(`Unknown column type '${column.type}'.`);
}

/** 1 行の検査。 見つけた問題を `{ table, column, primaryKey, code }` の配列で返す。 */
export function checkRow(table, row, facts) {
  const issues = [];
  for (const column of table.columns) {
    const code = columnIssue(column, row[column.name], facts[column.name]);
    if (code) issues.push({ table: table.name, column: column.name, primaryKey: primaryKeyLabel(table, row), code });
  }
  return issues;
}

/** 読んだ値から事実を作る (Postgres のように型が厳しい側)。 */
export function factsFromValues(table, row) {
  const facts = {};
  for (const column of table.columns) {
    const value = row[column.name];
    let storage;
    if (value === null || value === undefined) storage = "null";
    else if (typeof value === "string") storage = "text";
    else if (value instanceof Uint8Array) storage = "blob";
    else if (Number.isInteger(value)) storage = "integer";
    else storage = typeof value === "number" ? "real" : "unknown";
    facts[column.name] = { storage };
  }
  return facts;
}

/** 問題の集まり。 件数は全部数え、主キーの一覧は上限まで持つ。 */
export class IssueLog {
  static LIMIT = 100;

  #items = [];
  #total = 0;
  #byCode = {};

  add(issues) {
    for (const issue of issues) {
      this.#total += 1;
      this.#byCode[issue.code] = (this.#byCode[issue.code] ?? 0) + 1;
      if (this.#items.length < IssueLog.LIMIT) this.#items.push(issue);
    }
  }

  get total() {
    return this.#total;
  }

  toJSON() {
    return { total: this.#total, byCode: { ...this.#byCode }, items: [...this.#items], truncated: this.#total > this.#items.length };
  }
}
