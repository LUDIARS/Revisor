// DB のエラーをアプリへ出す唯一の口 (設計 §3.5 の M4、Excubitor の local-postgres の仕様)。
//
// Postgres のエラーは DETAIL・WHERE・HINT・メッセージ本文に行の値を引用しうる
// (例: 一意制約の `Key (id)=(...) already exists`、型の変換の `invalid input syntax ... "<値>"`)。
// driver のエラーには実行した SQL とパラメータも付く。 これらをログや HTTP の応答へ
// 流さないため、driver から出るエラーはすべてここで作り直し、エラーコード (SQLSTATE)・
// 表名・制約名だけを持つ `RevisorDbError` にする。 元のエラーは cause にも残さない
// (cause をたどると DETAIL とパラメータに届いてしまう)。
//
// 口を通さずに driver のエラーを外へ出していないことは、テストで確かめる
// (test/db-error.test.mjs: driver を読み込むファイルの限定と、Postgres の driver が
// 投げるエラーの形)。

/** SQLSTATE (5 文字) か、接続の失敗などの driver のコード (`ECONNREFUSED` など)。 */
const SAFE_CODE = /^[A-Z0-9_]{1,40}$/;
/** 表名・制約名は Revisor のスキーマの識別子だけ。 引用符や空白を含むものは出さない。 */
const SAFE_IDENTIFIER = /^[a-z_][a-z0-9_]{0,62}$/;

/** 作り直した DB のエラー。 値・SQL・パラメータを持たない。 */
export class RevisorDbError extends Error {
  constructor({ backend, code = null, table = null, constraint = null }) {
    super(describe({ backend, code, table, constraint }));
    this.name = "RevisorDbError";
    this.backend = backend;
    this.code = code;
    this.table = table;
    this.constraint = constraint;
  }
}

function describe({ backend, code, table, constraint }) {
  const parts = [code ? `code ${code}` : "no error code"];
  if (table) parts.push(`table ${table}`);
  if (constraint) parts.push(`constraint ${constraint}`);
  return `Revisor ${backend} database error (${parts.join(", ")}).`;
}

function safe(value, pattern) {
  return typeof value === "string" && pattern.test(value) ? value : null;
}

/**
 * driver のエラーを、出してよい項目だけの `RevisorDbError` にする。 既に作り直したものは
 * そのまま返す。 driver の外で起きた誤り (口の使い方の誤りなど) はここへ渡さないこと。
 */
export function redactDbError(error, { backend = "postgres" } = {}) {
  if (error instanceof RevisorDbError) return error;
  return new RevisorDbError({
    backend,
    code: safe(error?.code, SAFE_CODE),
    // postgres.js は表名・制約名を table_name / constraint_name に入れる。
    table: safe(error?.table_name ?? error?.table, SAFE_IDENTIFIER),
    constraint: safe(error?.constraint_name ?? error?.constraint, SAFE_IDENTIFIER),
  });
}
