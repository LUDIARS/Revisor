// The browser and tests share the same request implementation.
export function createClientRequest(sessionToken, fetch) {

  const sessionHeaders = { 'X-Revisor-Session': sessionToken };

  async function request(path, options = {}) {
    const response = await fetch(path, {
      ...options,
      headers: { ...sessionHeaders, ...(options.headers || {}) },
    });
    const body = await response.json();
    if (!response.ok) {
      // チェーンの口は error を { code, retryable, message } で返す。 ほかは文章。
      const detail = body.error;
      const failure = new Error((typeof detail === 'object' && detail !== null ? detail.message || detail.code : detail) || 'Request failed');
      failure.refused = true;
      failure.code = detail?.code || body.code;
      throw failure;
    }
    return body;
  }

  return request;
}

export const CLIENT_REQUEST_SOURCE = `const request = (${createClientRequest.toString()})(sessionToken, fetch);`;
