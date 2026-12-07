import { resolveServiceLoopbackUrl } from "./catalog.mjs";

/**
 * Concordia の loopback URL。場所の正本は Excubitor catalog なので、catalog が
 * 引けない環境ではコンテキストも通知も無い状態で動く (どちらも任意機能)。
 */
export function optionalConcordiaUrl(cwd, enabled) {
  if (!enabled) return null;
  try {
    return resolveServiceLoopbackUrl(cwd, "concordia");
  } catch {
    return null;
  }
}

function normalizeRepository(value) {
  return String(value ?? "")
    .trim()
    .replace(/\\/g, "/")
    .replace(/\.git$/, "")
    .replace(/^https:\/\/github\.com\//i, "")
    .replace(/^(?:ssh:\/\/)?git@github\.com[:/]/i, "")
    .toLowerCase();
}

function conversationText(entries) {
  return entries
    .map((entry) => JSON.stringify(entry.payload))
    .join("\n")
    .slice(-16_000);
}

export async function loadConcordiaContext({
  baseUrl,
  repository,
  headRef,
  transport = fetch,
}) {
  if (!baseUrl) return null;
  try {
    const response = await transport(
      `${baseUrl.replace(/\/$/, "")}/v1/work/conversations?max_sessions=100&limit_per_session=80`,
      { signal: AbortSignal.timeout(3_000) },
    );
    if (!response.ok) return null;
    const body = await response.json();
    const matching = (body.sessions ?? []).filter((item) =>
      normalizeRepository(item.session?.repo_origin) === normalizeRepository(repository));
    const selected = matching.find((item) => item.session?.branch === headRef) ?? matching[0];
    if (!selected) return null;
    return {
      sessionId: selected.session.id,
      provider: selected.session.provider,
      text: conversationText(selected.conversation ?? []),
      source: "concordia-http",
    };
  } catch {
    // Concordia is optional: when it is stopped or slow the review uses PR evidence only.
    return null;
  }
}

/**
 * Concordia の登録で project code の登録元 (GitHub の URL) を引く。
 * DB は開かず、Concordia の読み取り専用の口 `GET /v1/project-codes/:code/origin` を呼ぶ。
 * 登録が無ければ null。Concordia に届かない・答えが読めないときは投げる
 * (呼ぶ側は「確かめられない」として扱い、登録済みとは見なさない)。
 */
export async function readConcordiaProjectOrigin({ baseUrl, code, transport = fetch }) {
  if (!baseUrl) throw new Error("concordia-unavailable");
  const response = await transport(
    `${baseUrl.replace(/\/$/, "")}/v1/project-codes/${encodeURIComponent(code)}/origin`,
    { signal: AbortSignal.timeout(3_000) },
  );
  if (response.status === 404 || response.status === 400) return null;
  if (!response.ok) throw new Error(`concordia-status-${response.status}`);
  const body = await response.json();
  if (body?.code !== code) throw new Error("concordia-invalid-response");
  if (body.repo_origin === null) return null;
  if (typeof body.repo_origin !== "string") throw new Error("concordia-invalid-response");
  return body.repo_origin;
}

export async function notifyConcordia({
  baseUrl,
  sessionId,
  text,
  transport = fetch,
}) {
  if (!baseUrl || !sessionId) return false;
  try {
    const response = await transport(
      `${baseUrl.replace(/\/$/, "")}/v1/sessions/${encodeURIComponent(sessionId)}/inject`,
      {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ text, source: "revisor" }),
        signal: AbortSignal.timeout(3_000),
      },
    );
    return response.ok;
  } catch {
    // Notification is best-effort and must not change the review verdict.
    return false;
  }
}

/**
 * Concordia の共有 chat channel へ投稿する。`報告` channel は Concordia の
 * Discord egress により #houkoku へ配送される。通知は任意機能なので、到達不能や
 * Discord 無効時の失敗を Revisor の PR 状態へ波及させない。
 */
export async function notifyConcordiaChat({
  baseUrl,
  sessionId,
  channel = "報告",
  authorLabel = "Revisor",
  text,
  transport = fetch,
}) {
  // Concordia egress intentionally rejects chat rows without an active session
  // binding. Returning false here avoids reporting an accepted database write as
  // a Discord delivery when a CLI-only PR has no submitting session.
  if (!baseUrl || !sessionId || !text) return false;
  try {
    const response = await transport(
      `${baseUrl.replace(/\/$/, "")}/v1/chat`,
      {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          channel,
          session_id: sessionId,
          author_label: authorLabel,
          text,
        }),
        signal: AbortSignal.timeout(3_000),
      },
    );
    return response.ok;
  } catch {
    // Discord/Concordia notifications are best-effort lifecycle observability.
    return false;
  }
}

export function targetDomainQuestion(repository, number) {
  return [
    `PRレビュー: ${repository}#${number} の差分から対象ドメインを自動生成できませんでした。`,
    "対象ドメインと、追加すべき spec の責務・境界を指定してください。",
    "```ask",
    JSON.stringify({
      question: `${repository}#${number} の対象ドメインをどう定義しますか？`,
      multiSelect: false,
      options: [
        {
          label: "既存ドメイン",
          description: "既存ドメイン名と、この差分が担う責務を自由文で回答する",
        },
        {
          label: "新規ドメイン",
          description: "新しいドメイン名・責務・境界を自由文で回答する",
        },
        {
          label: "対象外",
          description: "ドメイン情報を持たない変更として扱う理由を回答する",
        },
      ],
    }),
    "```",
  ].join("\n");
}
