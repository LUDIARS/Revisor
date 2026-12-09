import { dbCredential } from "../db-credentials.mjs";
import { RevisorError } from "../errors.mjs";

// KVS (Garnet の `garnet-app`) を使うかどうか (spec/feature/kvs-signals.md の SPEC-KVS-SIGNALS-TARGET)。
//
// - 既定は使わない。 今までどおり、合図はファイルの lock と 250 ms の確認で、UI への通知は
//   サーバのプロセスの中だけで回る。
// - `REVISOR_KVS=on` で使う。 接続 URL は `REVISOR_KVS_URL` (Excubitor が Vault からサーバにだけ渡し、
//   入口で process.env から外して預かる src/db-credentials.mjs)。 URL が無ければ止める
//   (黙って KVS 無しで動かない)。
// - URL を置いただけでは使わない。 切り替え (移行の段階 F) で `REVISOR_KVS=on` を置く。
//
// 接続 URL はパスワードを含むので、目標 (target) の外へは出さない。

export const KVS_SWITCH_ENV = "REVISOR_KVS";
export const KVS_URL_ENV = "REVISOR_KVS_URL";

export const KVS_DISABLED = Object.freeze({ kind: "none" });

export class KvsTarget {
  #url;

  constructor(url) {
    if (typeof url !== "string" || url.trim() === "") {
      throw new RevisorError("A KVS target needs a connection URL.");
    }
    this.#url = url;
    Object.freeze(this);
  }

  get kind() {
    return "kvs";
  }

  /** 接続 URL。 driver へ渡すときだけ読む。 */
  connectionUrl() {
    return this.#url;
  }

  toJSON() {
    return { kind: "kvs" };
  }
}

/** env から、KVS を使うか (使うならその目標) を決める。 */
export function resolveKvsTarget(env = process.env) {
  const configured = String(env[KVS_SWITCH_ENV] ?? "").trim().toLowerCase();
  if (configured === "" || configured === "off") return KVS_DISABLED;
  if (configured !== "on") {
    throw new RevisorError(`${KVS_SWITCH_ENV} must be 'on' or 'off'.`);
  }
  const url = dbCredential(KVS_URL_ENV, env);
  if (url === null) {
    throw new RevisorError(
      `${KVS_SWITCH_ENV}=on needs ${KVS_URL_ENV}. Excubitor passes it to the Revisor server from Vault;`
      + " the server hands it to the workers it starts.",
    );
  }
  return new KvsTarget(url);
}
