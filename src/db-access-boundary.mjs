import { RevisorError } from "./errors.mjs";
import { withoutDbCredentials, workerCredentialEnvironment } from "./db-credentials.mjs";

// DB に触ってよいプロセスの境界 (spec/feature/db-access-boundary.md、持ち主の判断 D6 の R-a)。
//
// 状態 DB を開いてよいのは Revisor サーバと、サーバが起動したワーカーだけ。 CLI・pre-push
// hook・Praesidium のような「AI セッションのシェルから起動される」プロセスは、サーバの
// loopback の API を通して読み書きする。 Postgres へ移ったあと、DB の資格情報を受け取るのは
// Excubitor が起動するサーバだけになり、ワーカーはその環境を引き継ぐ (src/db-credentials.mjs)。
//
// この印は認証ではない。 同じ OS ユーザーのプロセスは環境変数を偽れる。 ここで守るのは
// 「コードの経路として、CLI や hook から DB を開かない」ことで、資格情報そのものの保護は
// Postgres の資格情報をサーバにだけ渡すこと (R-4 以降) が担う。

/** サーバがワーカーを起動するときに付ける環境変数。 */
export const DB_ROLE_ENV = "REVISOR_DB_ROLE";

export const DB_ROLES = Object.freeze({
  /** `revisor serve`。 DB の持ち主。 */
  SERVER: "server",
  /** サーバ (またはサーバが起動したワーカー) が起動した `revisor run-worker`。 */
  WORKER: "worker",
  /** それ以外の CLI・hook。 DB を開かず、サーバの API を呼ぶ。 */
  CLIENT: "client",
});

const KNOWN_ROLES = new Set(Object.values(DB_ROLES));

export class DbBoundaryError extends RevisorError {
  constructor(message) {
    super(message);
    this.name = "DbBoundaryError";
  }
}

// 宣言はプロセスの入口 (cli.mjs の起動部) だけが行う。 宣言の無いプロセス (テストや
// ライブラリとしての読み込み) は制限しない。 入口を持たない呼び出しまで縛ると、
// テストのたびに役割の宣言が要り、境界の意味が「宣言を忘れたら落ちる」に変わる。
let declaredRole = null;

export function declareProcessDbRole(role) {
  if (!KNOWN_ROLES.has(role)) throw new TypeError(`Unknown Revisor DB role '${role}'.`);
  declaredRole = role;
}

export function processDbRole() {
  return declaredRole;
}

/** テスト用: 宣言を取り消す。 */
export function resetProcessDbRole() {
  declaredRole = null;
}

/** 状態 DB を開く直前に呼ぶ。 CLI・hook と宣言したプロセスでは開かせない。 */
export function assertDbAccessAllowed() {
  if (declaredRole !== DB_ROLES.CLIENT) return;
  throw new DbBoundaryError(
    "この Revisor のプロセス (CLI / hook) は状態 DB を開けません。"
    + "DB に触るのは Revisor サーバとサーバが起動したワーカーだけで、"
    + "CLI と hook はサーバの loopback API を通します (spec/feature/db-access-boundary.md)。",
  );
}

/**
 * CLI の引数から、このプロセスの役割を決める。
 *
 * - `serve` / `ui` はサーバ。
 * - `run-worker` はサーバが起動したときだけ通す (`DB_ROLE_ENV` が worker)。 手で起動した
 *   ワーカーは、Postgres へ移ったあと資格情報を持たないので、ここで先に断る。
 * - それ以外はすべて client。
 */
export function dbRoleForCommand(args, env = process.env) {
  const [command] = args;
  if ((command === "serve" || command === "ui") && args.length === 1) return DB_ROLES.SERVER;
  if (command === "run-worker" && args.length === 1) {
    if (env[DB_ROLE_ENV] === DB_ROLES.WORKER) return DB_ROLES.WORKER;
    throw new DbBoundaryError(
      "revisor run-worker は Revisor サーバが起動します。手で起動しないでください。"
      + "審査を進めるには、サーバが動いている状態で revisor pr submit / revisor pr retry を使います。",
    );
  }
  return DB_ROLES.CLIENT;
}

/**
 * サーバ・ワーカーがワーカーを起動するときの環境。 入口で process.env から外して預かった
 * DB・KVS の接続 URL (本番とテスト用) を、ワーカーにだけ付け直す (src/db-credentials.mjs)。
 */
export function workerSpawnEnvironment(env = process.env) {
  return {
    ...withoutDbCredentials(env),
    ...workerCredentialEnvironment(env),
    [DB_ROLE_ENV]: DB_ROLES.WORKER,
  };
}

/**
 * 審査の中で走らせる登録テストなどへ渡す環境: DB の役割の印と、DB・KVS の接続 URL
 * (本番もテスト用も) を外す。 テスト用の URL は、DB が要る印の付いた登録テストにだけ
 * 呼ぶ側 (`ci.mjs`) が付け直す。
 */
export function withoutDbAccess(env) {
  return withoutKvsSwitch(withoutDbCredentials(withoutDbRole(env)));
}

// KVS を使うかの印 (`kvs/kvs-target.mjs` の REVISOR_KVS)。 URL を外した子に印だけが残ると、
// その子が Revisor を起動したときに「URL が無い」で止まる。 登録テストには渡さない。
const KVS_SWITCH_ENV = "REVISOR_KVS";

function withoutKvsSwitch(env) {
  const out = {};
  for (const [key, value] of Object.entries(env ?? {})) {
    if (key.toUpperCase() !== KVS_SWITCH_ENV) out[key] = value;
  }
  return out;
}

/** DB の役割の印を外した写し。 */
export function withoutDbRole(env) {
  const out = {};
  for (const [key, value] of Object.entries(env ?? {})) {
    // Windows の環境変数は大文字小文字を区別しないので、比べるときも区別しない。
    if (key.toUpperCase() !== DB_ROLE_ENV) out[key] = value;
  }
  return out;
}
