// 登録テスト (準備段・テスト・Augur 動作ブロック) に渡す環境変数。
//
// 審査は開発用のチェックアウトを組み立てて試すので、 本番向けの設定を引き継ぐと準備段が壊れる。
// ワーカーの環境に NODE_ENV=production (や npm の dev 省略) があると `npm install` / `npm ci` が
// devDependencies (typescript 等) を入れず、 後段の build が `tsc` 不在で落ちる。 ワーカーをどこから
// 起動したかで NODE_ENV の有無が変わるため、 同じ PR が通ったり落ちたりする。
//
// SRP: 環境の組み立てだけ。 元の env は変えずに写しを返す。

import { withoutDbAccess } from "./db-access-boundary.mjs";
import { MERGE_REPOSITORIES_ROOT_ENV } from "./merge-repository.mjs";

/** 外す npm の設定 (Windows の環境変数は大文字小文字を区別しないので小文字で比べる)。 */
const NPM_DEV_OMITTING_KEYS = new Set(["npm_config_production", "npm_config_only"]);

function omitsDev(key, value) {
  const name = key.toLowerCase();
  if (name === "node_env") return String(value).trim().toLowerCase() === "production";
  if (NPM_DEV_OMITTING_KEYS.has(name)) return true;
  if (name === "npm_config_omit") return String(value).split(/[\s,]+/).includes("dev");
  return false;
}

/**
 * 審査ホストの置き場所の設定。 審査対象のテスト (Revisor 自身のテストを含む) が読むと、
 * fixture の merge repository を本番の置き場所に作り、 前回の fixture や本番の clone と
 * ぶつかる。 CLI は設定 `mergeRepositoriesRoot` があるとこの変数へ写すため、
 * 設定済みの審査ホストではサーバの環境に載る (SPEC-MERGE-REPOSITORIES-ROOT)。
 */
const HOST_PLACEMENT_KEYS = new Set([MERGE_REPOSITORIES_ROOT_ENV.toLowerCase()]);

/**
 * 登録テスト用の環境: 開発依存を省かせる設定、 状態 DB の役割の印と DB・KVS の接続 URL、
 * 審査ホストの置き場所の設定を外した写し。
 */
export function registeredTestEnvironment(env) {
  const out = {};
  // 審査対象のコードに、ワーカーの「DB に触ってよい」印と接続 URL を引き継がない。
  // テスト用の URL は DB が要る印の付いた登録テストにだけ ci.mjs が付け直す
  // (spec/feature/db-access-boundary.md)。
  for (const [key, value] of Object.entries(withoutDbAccess(env))) {
    if (HOST_PLACEMENT_KEYS.has(key.toLowerCase())) continue;
    if (!omitsDev(key, value)) out[key] = value;
  }
  return out;
}
