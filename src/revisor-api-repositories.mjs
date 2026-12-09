import { createRevisorApiClient } from "./revisor-api-client.mjs";
import { findRepositoryByRoot } from "./repository-path.mjs";

/**
 * 登録リポジトリの読み書きを、サーバの API 越しに行う口。
 *
 * `LocalPrStore` のうち、CLI・hook・Praesidium が使う 4 つの操作だけを同じ形で持つ。
 * 呼ぶ側 (push guard・ブランチの push・push handoff・Structor の照合) は、DB の口と
 * この口のどちらを渡されても同じに動く (spec/feature/db-access-boundary.md)。
 */
export class ApiRepositoryRegistry {
  #api;

  constructor({ api = createRevisorApiClient() } = {}) {
    this.#api = api;
  }

  async listRepositories() {
    const body = await this.#api.get("/v1/repositories");
    return Array.isArray(body?.repositories) ? body.repositories : [];
  }

  async findRepositoryByPath(rootPath) {
    return findRepositoryByRoot(await this.listRepositories(), rootPath);
  }

  async getRepository(repository) {
    const wanted = String(repository).toLowerCase();
    return (await this.listRepositories())
      .find((candidate) => String(candidate.repository).toLowerCase() === wanted) ?? null;
  }

  async updatePushGuard(repository, pushGuard) {
    const body = await this.#api.post(
      `/v1/repositories/${encodeURIComponent(repository)}/push-guard`,
      { pushGuard },
    );
    return body?.repository ?? null;
  }

  /** DB の口と同じ後始末の形。 API の口は何も抱えていない。 */
  async close() {}
}
