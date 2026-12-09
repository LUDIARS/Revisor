// @implements spec/feature/approved-push-handoff.md — ledger access through the Revisor server
import { RevisorApiError, createRevisorApiClient } from "./revisor-api-client.mjs";

/**
 * push handoff の台帳を、サーバの API 越しに読み書きする口。
 *
 * `PushHandoffStore` (DB の口) と同じ find / create / transition / close を持つ。
 * `revisor push --handoff` は CLI なので台帳の DB を開かず、こちらを使う
 * (spec/feature/db-access-boundary.md)。 状態の比較 (from が今の状態と一致するときだけ
 * 進める) はサーバの中で DB の 1 文として行う。
 */
export class ApiPushHandoffLedger {
  #api;

  constructor({ api = createRevisorApiClient() } = {}) {
    this.#api = api;
  }

  async find(id) {
    try {
      // 台帳は承認の記録を持つので、読み取りでも token を付ける (server-cli-api.mjs)。
      const body = await this.#api.get(`/v1/push-handoffs/${encodeURIComponent(id)}`, { authenticated: true });
      return body?.handoff ?? null;
    } catch (error) {
      if (error instanceof RevisorApiError && error.status === 404) return null;
      throw error;
    }
  }

  async create(handoff, sessionId, digest, now) {
    const body = await this.#api.post("/v1/push-handoffs", { handoff, sessionId, digest, now });
    return body?.created === true;
  }

  async transition(id, from, to, detail, now) {
    try {
      await this.#api.post(`/v1/push-handoffs/${encodeURIComponent(id)}/transition`, { from, to, detail, now });
    } catch (error) {
      // DB の口と同じ文言で止める。 呼ぶ側は「誰かが先に進めた」ことだけを知ればよい。
      if (error instanceof RevisorApiError && error.status === 409) {
        throw new Error("Handoff ownership changed; refusing publication");
      }
      throw error;
    }
  }

  async close() {}
}
