import { request as httpRequest } from "node:http";
import { fileURLToPath } from "node:url";
import { resolveManagedServicePort } from "./catalog.mjs";
import { RevisorError } from "./errors.mjs";
import { workflowAuthorizationHeaders } from "./workflow-authorization.mjs";

// CLI・hook から Revisor サーバの loopback API を呼ぶ口 (spec/feature/db-access-boundary.md)。
//
// CLI と hook は状態 DB を開かない。 読み書きはすべてここを通してサーバへ頼む。
//
// fetch (undici) は応答ヘッダを 300 秒で打ち切るため、 マージ・後送・スイープのように
// サーバの中で git と GitHub を待つ呼び出しには使えない。 node:http で 1 本の期限を持つ。

/** 一覧・照会・記録の書き込みの期限。 */
export const DEFAULT_API_TIMEOUT_MS = 2 * 60_000;
/** マージ・後送・スイープ (サーバの中で git・GitHub・登録 checkout を待つ) の期限。 */
export const LONG_API_TIMEOUT_MS = 60 * 60_000;
/** 応答の上限。 全件の PR 一覧 (解析結果は含まない) が収まる大きさにしてある。 */
const MAX_RESPONSE_BYTES = 64 * 1024 * 1024;

// サービスの場所は、呼び出し元の cwd ではなく Revisor 自身の置き場から引く。 hook は
// 任意の登録 checkout で、CLI は任意の worktree で走るので、cwd からは引けないことがある。
const RUNTIME_DIRECTORY = fileURLToPath(new URL(".", import.meta.url));

export class RevisorApiError extends RevisorError {
  constructor(message, { status, body } = {}) {
    super(message);
    this.name = "RevisorApiError";
    this.status = status;
    this.body = body;
  }
}

export class RevisorServerUnavailableError extends RevisorError {
  constructor(url, cause) {
    super(
      `Revisor サーバ (${url}) に届きません。CLI と hook は状態 DB を直接開かず、`
      + "サーバの API を通して読み書きします。Excubitor で Revisor を起動してから再実行してください。",
      { cause },
    );
    this.name = "RevisorServerUnavailableError";
  }
}

const UNREACHABLE_CODES = new Set(["ECONNREFUSED", "ECONNRESET", "EHOSTUNREACH", "ENOTFOUND", "EADDRNOTAVAIL"]);

export function resolveRevisorApiUrl(env = process.env) {
  return `http://127.0.0.1:${resolveManagedServicePort(RUNTIME_DIRECTORY, env, "revisor")}`;
}

function errorMessage(body, status) {
  if (typeof body?.error === "string") return body.error;
  if (typeof body?.error?.message === "string") return body.error.message;
  return `Revisor API returned HTTP ${status}.`;
}

/**
 * @param {object} [options]
 * @param {NodeJS.ProcessEnv} [options.env]
 * @param {string|null} [options.baseUrl] 既定は catalog (または Excubitor の注入した REVISOR_PORT)。
 * @param {Function} [options.requestImpl] テスト用の node:http request の差し替え。
 * @param {Function} [options.authorize] 変更系の要求に付ける認可ヘッダを返す。
 */
export function createRevisorApiClient({
  env = process.env,
  baseUrl = null,
  requestImpl = httpRequest,
  authorize = workflowAuthorizationHeaders,
} = {}) {
  let resolvedBase = baseUrl;
  const base = () => {
    resolvedBase ??= resolveRevisorApiUrl(env);
    return resolvedBase;
  };

  function call(method, path, { body, timeoutMs = DEFAULT_API_TIMEOUT_MS, query, authenticated = false } = {}) {
    const url = new URL(path, base());
    if (url.protocol !== "http:" || url.hostname !== "127.0.0.1" || url.username || url.password) {
      throw new RevisorError("The Revisor API client only talks to plain loopback HTTP.");
    }
    for (const [name, value] of Object.entries(query ?? {})) {
      for (const item of Array.isArray(value) ? value : [value]) {
        if (item !== undefined && item !== null) url.searchParams.append(name, String(item));
      }
    }
    // 読み取り (GET) は loopback だけで通る。 変更系と、読み取りでも token が要るもの
    // (`authenticated`) には、サーバと同じ workflow token を付ける。 token はローカルの
    // 暗号化した設定から読み、コマンドラインにもログにも出さない。
    const headers = {
      accept: "application/json",
      ...(body === undefined ? {} : { "content-type": "application/json" }),
      ...(method === "GET" && !authenticated ? {} : authorize(env)),
    };
    const payload = body === undefined ? undefined : JSON.stringify(body);
    return new Promise((resolve, reject) => {
      let settled = false;
      let req;
      const finish = (error, value) => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        req?.destroy();
        if (error) reject(error); else resolve(value);
      };
      const timer = setTimeout(() => finish(new RevisorError(
        `Revisor API ${method} ${url.pathname} did not answer within ${Math.round(timeoutMs / 1000)} seconds.`,
      )), timeoutMs);
      try {
        req = requestImpl(url, { method, headers, agent: false }, (response) => {
          const chunks = [];
          let size = 0;
          response.on("error", (error) => finish(error));
          response.on("aborted", () => finish(new RevisorError("Revisor API response was aborted.")));
          response.on("data", (chunk) => {
            if (settled) return;
            size += chunk.length;
            if (size > MAX_RESPONSE_BYTES) {
              finish(new RevisorError("Revisor API response is too large."));
              return;
            }
            chunks.push(chunk);
          });
          response.on("end", () => {
            if (settled) return;
            const text = Buffer.concat(chunks).toString("utf8");
            let parsed = null;
            try {
              parsed = text.length === 0 ? null : JSON.parse(text);
            } catch {
              if (response.statusCode >= 200 && response.statusCode < 300) {
                finish(new RevisorError("Revisor API returned a body that is not JSON."));
                return;
              }
            }
            if (response.statusCode >= 200 && response.statusCode < 300) {
              finish(null, parsed);
              return;
            }
            finish(new RevisorApiError(errorMessage(parsed, response.statusCode), {
              status: response.statusCode,
              body: parsed,
            }));
          });
        });
        req.on("error", (error) => finish(UNREACHABLE_CODES.has(error?.code)
          ? new RevisorServerUnavailableError(url.origin, error)
          : error));
        req.end(payload);
      } catch (error) {
        finish(error);
      }
    });
  }

  return {
    get: (path, options) => call("GET", path, options),
    post: (path, body = {}, options) => call("POST", path, { ...options, body }),
    patch: (path, body = {}, options) => call("PATCH", path, { ...options, body }),
  };
}
