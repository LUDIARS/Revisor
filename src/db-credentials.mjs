// DB と KVS の接続 URL (資格情報を含む) の受け渡し (spec/feature/db-access-boundary.md)。
//
// - 本番の URL (`REVISOR_DATABASE_URL`・`REVISOR_KVS_URL`) は Excubitor がサーバの環境にだけ渡す。
//   ワーカーはサーバから `workerSpawnEnvironment` で引き継ぐ。
// - テスト用の URL (`TEST_DATABASE_URL`・`TEST_KVS_URL`) は、DB が要る印の付いた登録テストの
//   子にだけ渡す (`ci.mjs`)。
//
// プロセスの入口 (`cli.mjs`) で `adoptDbCredentials` を呼び、これらを process.env から外して
// このモジュールの中にだけ持つ。 子プロセス (git・審査の AI・登録テスト・Augur など) は
// 既定で process.env を引き継ぐので、外しておけば渡し忘れではなく「渡すと決めた所だけ」に届く。

/** サーバとワーカーだけが持つ本番の接続 URL。 */
export const PRODUCTION_CREDENTIAL_ENV = Object.freeze(["REVISOR_DATABASE_URL", "REVISOR_KVS_URL"]);
/** DB が要る登録テストにだけ渡すテスト用の接続 URL。 */
export const TEST_CREDENTIAL_ENV = Object.freeze(["TEST_DATABASE_URL", "TEST_KVS_URL"]);

const ADOPTED_ENV = Object.freeze([...PRODUCTION_CREDENTIAL_ENV, ...TEST_CREDENTIAL_ENV]);

// 上の名前に加えて、接続 URL と Postgres の資格情報の形の変数は、登録テストなどへ渡さない
// (別のサービスの URL が紛れ込んでも届かないように)。
const CREDENTIAL_NAME = /(?:^|_)(?:DATABASE|KVS)_URL$|^PGPASSWORD$|^PGPASSFILE$/i;

const held = new Map();

function keysNamed(env, name) {
  // Windows の環境変数は大文字小文字を区別しないので、写しの env でも区別せずに探す。
  return Object.keys(env ?? {}).filter((key) => key.toUpperCase() === name);
}

function nonEmpty(value) {
  return typeof value === "string" && value.trim() !== "" ? value : null;
}

/**
 * 接続 URL を env から外して、このプロセスの中にだけ持つ。 入口で 1 回呼ぶ。
 * 既に持っている名前は、env に新しい値があれば置き換える。
 */
export function adoptDbCredentials(env = process.env) {
  for (const name of ADOPTED_ENV) {
    for (const key of keysNamed(env, name)) {
      const value = nonEmpty(env[key]);
      if (value !== null) held.set(name, value);
      delete env[key];
    }
  }
}

/** テスト用: 持っている URL を捨てる。 */
export function forgetDbCredentials() {
  held.clear();
}

/** 名前の値。 env に在ればそれ、無ければ入口で預かった値、どちらも無ければ null。 */
export function dbCredential(name, env = process.env) {
  for (const key of keysNamed(env, name)) {
    const value = nonEmpty(env[key]);
    if (value !== null) return value;
  }
  return held.get(name) ?? null;
}

function pick(names, env) {
  const out = {};
  for (const name of names) {
    const value = dbCredential(name, env);
    if (value !== null) out[name] = value;
  }
  return out;
}

/** 接続 URL と資格情報の形の変数を外した写し。 元の env は変えない。 */
export function withoutDbCredentials(env) {
  const out = {};
  for (const [key, value] of Object.entries(env ?? {})) {
    if (!CREDENTIAL_NAME.test(key)) out[key] = value;
  }
  return out;
}

/** ワーカーへ引き継ぐ URL (本番とテスト用)。 */
export function workerCredentialEnvironment(env = process.env) {
  return pick(ADOPTED_ENV, env);
}

/** DB が要る登録テストへ渡すテスト用の URL。 */
export function testDatabaseEnvironment(env = process.env) {
  return pick(TEST_CREDENTIAL_ENV, env);
}
