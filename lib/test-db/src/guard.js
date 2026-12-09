/** The only account the tool accepts: the CREATEDB-only role of pg-test / the user of garnet-test. */
export const TEST_ACCOUNT = 'ludiars_test';

const LOOPBACK = new Set(['127.0.0.1', '[::1]', '::1', 'localhost']);
const PROTOCOLS = {
  postgres: new Set(['postgres:', 'postgresql:']),
  kvs: new Set(['redis:']),
};

/**
 * Parses a test URL and refuses anything that is not the test account on a loopback
 * address. This keeps the tool off pg-local / garnet-app (other accounts) and off
 * remote servers. Errors describe the problem without quoting the URL (it holds a password).
 */
export function parseTestUrl(url, kind) {
  let parsed;
  try {
    parsed = new URL(url);
  } catch {
    throw new Error(`the ${kind} test URL is not a valid URL`);
  }
  if (!PROTOCOLS[kind]?.has(parsed.protocol)) throw new Error(`the ${kind} test URL has an unexpected scheme`);
  if (!LOOPBACK.has(parsed.hostname)) throw new Error(`the ${kind} test URL must point at a loopback address`);
  if (decodeURIComponent(parsed.username) !== TEST_ACCOUNT) {
    throw new Error(`the ${kind} test URL must use the test account ${TEST_ACCOUNT}; refusing other accounts (production or admin)`);
  }
  return parsed;
}

/** Same URL with another database (Postgres). */
export function withDatabase(url, database) {
  const parsed = new URL(url);
  parsed.pathname = `/${encodeURIComponent(database)}`;
  return parsed.toString();
}
