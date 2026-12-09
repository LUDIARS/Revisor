import { RevisorApiError } from "../../src/revisor-api-client.mjs";

/**
 * CLI のテスト用の、Revisor サーバの API の代わり。
 *
 * `routes` は "METHOD /path" をキーに、(body, options) を受けて応答の本文を返す関数を持つ。
 * 載っていない呼び出しは 404 の RevisorApiError で落とす。 呼ばれた順に `calls` へ残す。
 */
export function fakeRevisorApi(routes = {}) {
  const calls = [];
  const call = async (method, path, body, options) => {
    calls.push({ method, path, ...(body === undefined ? {} : { body }), ...(options ? { options } : {}) });
    const handler = routes[`${method} ${path}`];
    if (!handler) throw new RevisorApiError("Not found.", { status: 404, body: { error: "Not found." } });
    return handler(body, options);
  };
  return {
    calls,
    get: (path, options) => call("GET", path, undefined, options),
    post: (path, body = {}, options) => call("POST", path, body, options),
    patch: (path, body = {}, options) => call("PATCH", path, body, options),
  };
}

export function notFound(message = "Not found.") {
  return new RevisorApiError(message, { status: 404, body: { error: message } });
}
