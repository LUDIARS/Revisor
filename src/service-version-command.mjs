/**
 * `revisor version services <service...>` — 名指ししたサービスの版を答える。
 *
 * health と版ファイルはこのプロセスで測る。 「版を知りたい」のは多くの場合サービスが
 * おかしいときで、 Revisor 本体が落ちていても他サービスの版は答えられるようにしておく。
 *
 * 登録リポジトリと公開済みの版 (release state) は状態 DB にあるので、 サーバの API から
 * 受け取る (CLI は DB を開かない。spec/feature/db-access-boundary.md)。 サーバに届かない
 * ときは、 公開済みの版を空欄にして残りを答え、 そのことを書き添える。
 */

import { RevisorServerUnavailableError, createRevisorApiClient } from "./revisor-api-client.mjs";
import { collectServiceVersions, formatServiceVersionLine } from "./service-version.mjs";

function selectors(args) {
  return args.slice(2).filter((value) => !value.startsWith("--"));
}

function renderText(results) {
  return results.flatMap((result) => result.found
    ? result.services.map((service) => formatServiceVersionLine(service))
    : [`${result.requested}: not registered in Excubitor`]).join("\n");
}

async function registeredRepositories(api) {
  try {
    return { repositories: (await api.get("/v1/repositories")).repositories ?? [], reachable: true };
  } catch (error) {
    if (error instanceof RevisorServerUnavailableError) return { repositories: [], reachable: false };
    throw error;
  }
}

export async function runServiceVersionCommand(args, {
  cwd = process.cwd(),
  env = process.env,
  stdout = process.stdout,
  createApi = () => createRevisorApiClient({ env }),
  fetchImpl = fetch,
} = {}) {
  if (args[0] !== "version" || args[1] !== "services") return null;
  const api = createApi();
  const { repositories, reachable } = await registeredRepositories(api);
  const results = await collectServiceVersions(selectors(args), {
    cwd,
    repositories,
    releaseState: async (repository) => (await api.get(
      `/v1/repositories/${encodeURIComponent(repository)}/release-state`,
    )).releaseState ?? null,
    fetchImpl,
  });
  const note = reachable
    ? null
    : "Revisor サーバに届かないため、公開済みの版 (release state) は空欄です。";
  stdout.write(args.includes("--json")
    ? `${JSON.stringify({ versions: results, ...(note ? { note } : {}) }, null, 2)}\n`
    : `${renderText(results)}${note ? `\n(${note})` : ""}\n`);
  return 0;
}
