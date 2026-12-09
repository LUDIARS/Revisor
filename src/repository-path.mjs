// 登録 checkout のパスの照合。 状態 DB の側 (state-store) と、サーバの API 越しに一覧を
// 受け取る側 (CLI・hook) で同じ規則を使う。 規則が 2 つあると、DB 直読みでは見つかるのに
// API 越しでは見つからない、という差が生まれる。

function normalizeRoot(path) {
  return String(path).replace(/\\/g, "/").replace(/\/+$/, "").toLowerCase();
}

/** `rootPath` を登録 checkout に持つ記録を返す。 無ければ null。 */
export function findRepositoryByRoot(repositories, rootPath) {
  const normalized = normalizeRoot(rootPath);
  return (repositories ?? []).find((candidate) =>
    typeof candidate?.rootPath === "string" && normalizeRoot(candidate.rootPath) === normalized) ?? null;
}
