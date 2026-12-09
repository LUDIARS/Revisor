import { dbCredential } from "./db-credentials.mjs";
import { RevisorError } from "./errors.mjs";

// 状態 DB をどの実装で開くか。
//
// - 既定は SQLite (状態の置き場の `revisor.db`)。 Postgres への切り替え (R-9) までは本番もこれ。
// - `REVISOR_DB_BACKEND=postgres` で Postgres を使う。 接続 URL は `REVISOR_DATABASE_URL`
//   (Excubitor が Vault からサーバにだけ渡す。 入口で process.env から外して預かる
//   src/db-credentials.mjs)。 URL が無ければ SQLite へ戻さずに止める。
//
// - `REVISOR_DB_DUAL_WRITE=1` で二重書き (R-8。spec/feature/state-db-dual-write.md)。
//   `REVISOR_DB_BACKEND` の側が正本 (読む側・採番する側) になり、もう片側 (影) へ書き込みを写す。
//   sqlite + 二重書き = 段階 D、postgres + 二重書き = 段階 E (読み替え)。 どちらも URL が要る。
//
// 接続 URL はパスワードを含むので、目標 (target) の外へは出さない: 列挙できる項目にも、
// JSON にも、inspect の表示にも出ない。

export const DB_BACKEND_ENV = "REVISOR_DB_BACKEND";
export const DB_URL_ENV = "REVISOR_DATABASE_URL";
export const DB_DUAL_WRITE_ENV = "REVISOR_DB_DUAL_WRITE";

export const SQLITE_TARGET = Object.freeze({ kind: "sqlite" });

/**
 * 決まったファイルの SQLite。 `openRevisorDb` に渡した置き場ではなく、このファイルを開く。
 * 二重書きの影を別のファイルにするテストで使う (本番の影の SQLite は置き場の `revisor.db`)。
 */
export function sqliteFileTarget(path) {
  if (typeof path !== "string" || path.trim() === "") throw new TypeError("A SQLite file target needs a path.");
  return Object.freeze({ kind: "sqlite", path });
}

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

/**
 * 二重書き (spec/feature/state-db-dual-write.md)。 `primary` が正本 (読む・採番する・先に書く)、
 * `shadow` が影 (正本に書けた書き込みを同じ順で写す)。 片方は SQLite、片方は Postgres
 * (テストでは SQLite のファイル 2 つも使う)。
 */
export class DualWriteTarget {
  constructor({ primary, shadow }) {
    for (const side of [primary, shadow]) {
      if (side?.kind !== "sqlite" && side?.kind !== "postgres") {
        throw new TypeError("Each side of a dual-write target must be a SQLite or Postgres target.");
      }
    }
    if (primary.kind === "sqlite" && shadow.kind === "sqlite" && !shadow.path) {
      throw new TypeError("A SQLite shadow next to a SQLite primary needs its own file.");
    }
    this.primary = primary;
    this.shadow = shadow;
    Object.freeze(this);
  }

  get kind() {
    return "dual";
  }

  toJSON() {
    return { kind: "dual", primary: this.primary.kind, shadow: this.shadow.kind };
  }
}

/** 正本の実装の種類 ("sqlite" / "postgres")。 SQLite だけの一回きりの移行を当てるかの判断に使う。 */
export function primaryKind(target) {
  return target.kind === "dual" ? target.primary.kind : target.kind;
}

const ON = new Set(["1", "true", "on", "yes"]);
const OFF = new Set(["", "0", "false", "off", "no"]);

function dualWriteEnabled(env) {
  const configured = String(env[DB_DUAL_WRITE_ENV] ?? "").trim().toLowerCase();
  if (ON.has(configured)) return true;
  if (OFF.has(configured)) return false;
  throw new RevisorError(`${DB_DUAL_WRITE_ENV} must be '1' or '0'.`);
}

function postgresFromEnv(env, reason) {
  const url = dbCredential(DB_URL_ENV, env);
  if (url === null) {
    throw new RevisorError(
      `${reason} needs ${DB_URL_ENV}. Excubitor passes it to the Revisor server from Vault;`
      + " the server hands it to the workers it starts.",
    );
  }
  return new PostgresTarget(url);
}

/** env から、状態 DB を開く実装を決める。 */
export function resolveDbTarget(env = process.env) {
  const configured = String(env[DB_BACKEND_ENV] ?? "").trim().toLowerCase();
  const backend = configured === "" ? "sqlite" : configured;
  if (backend !== "sqlite" && backend !== "postgres") {
    throw new RevisorError(`${DB_BACKEND_ENV} must be 'sqlite' or 'postgres'.`);
  }
  const dual = dualWriteEnabled(env);
  if (!dual) {
    return backend === "sqlite" ? SQLITE_TARGET : postgresFromEnv(env, `${DB_BACKEND_ENV}=postgres`);
  }
  const postgres = postgresFromEnv(env, `${DB_DUAL_WRITE_ENV}=1`);
  return backend === "sqlite"
    ? new DualWriteTarget({ primary: SQLITE_TARGET, shadow: postgres })
    : new DualWriteTarget({ primary: postgres, shadow: SQLITE_TARGET });
}
