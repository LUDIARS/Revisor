import { dbCredential } from "./db-credentials.mjs";
import { RevisorError } from "./errors.mjs";

// 状態 DB をどの実装で開くか。
//
// - 既定は SQLite (状態の置き場の `revisor.db`)。 Postgres への切り替え (R-9) までは本番もこれ。
// - `REVISOR_DB_BACKEND=postgres` で Postgres を使う。 接続 URL は `REVISOR_DATABASE_URL`
//   (Excubitor が Vault からサーバにだけ渡す。 入口で process.env から外して預かる
//   src/db-credentials.mjs)。 URL が無ければ SQLite へ戻さずに止める。
//
// 接続 URL はパスワードを含むので、目標 (target) の外へは出さない: 列挙できる項目にも、
// JSON にも、inspect の表示にも出ない。

export const DB_BACKEND_ENV = "REVISOR_DB_BACKEND";
export const DB_URL_ENV = "REVISOR_DATABASE_URL";

export const SQLITE_TARGET = Object.freeze({ kind: "sqlite" });

export class PostgresTarget {
  #url;

  constructor(url) {
    if (typeof url !== "string" || url.trim() === "") {
      throw new RevisorError("A Postgres target needs a connection URL.");
    }
    this.#url = url;
    Object.freeze(this);
  }

  get kind() {
    return "postgres";
  }

  /** 接続 URL。 driver へ渡すときだけ読む。 */
  connectionUrl() {
    return this.#url;
  }

  toJSON() {
    return { kind: "postgres" };
  }
}

/** env から、状態 DB を開く実装を決める。 */
export function resolveDbTarget(env = process.env) {
  const configured = String(env[DB_BACKEND_ENV] ?? "").trim().toLowerCase();
  if (configured === "" || configured === "sqlite") return SQLITE_TARGET;
  if (configured !== "postgres") {
    throw new RevisorError(`${DB_BACKEND_ENV} must be 'sqlite' or 'postgres'.`);
  }
  const url = dbCredential(DB_URL_ENV, env);
  if (url === null) {
    throw new RevisorError(
      `${DB_BACKEND_ENV}=postgres needs ${DB_URL_ENV}. Excubitor passes it to the Revisor server from Vault;`
      + " the server hands it to the workers it starts.",
    );
  }
  return new PostgresTarget(url);
}
