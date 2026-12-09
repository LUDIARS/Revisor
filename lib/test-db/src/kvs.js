import { KVS_URL_ENV, requireTestEnv } from './env.js';
import { parseTestUrl } from './guard.js';
import { uniqueKeyPrefix } from './names.js';

async function loadDriver(driver) {
  if (driver) return driver;
  try {
    return (await import('ioredis')).default;
  } catch {
    throw new Error('the ioredis package is needed for test key prefixes; add it to devDependencies');
  }
}

/**
 * Connects with the options the KVS needs: Garnet answers INFO with NOPERM for the
 * test user, so the ready check is off.
 */
export async function openKvs(options = {}) {
  const url = options.url ?? requireTestEnv(KVS_URL_ENV, options.env);
  parseTestUrl(url, 'kvs');
  const Redis = await loadDriver(options.Redis);
  const client = new Redis(url, { enableReadyCheck: false, lazyConnect: true, maxRetriesPerRequest: 1, connectTimeout: 10_000 });
  try {
    await client.connect();
    await client.ping();
  } catch {
    client.disconnect();
    throw new Error('could not connect to the test KVS (check TEST_KVS_URL and that the test KVS is running)');
  }
  return { client, url };
}

/** Removes every key under `prefix` (SCAN + UNLINK); returns how many were removed. */
export async function deleteKeysUnder(client, prefix) {
  if (!/^test:[a-z0-9_:-]+:$/.test(prefix)) throw new Error('only key prefixes made by @ludiars/test-db can be cleaned up');
  let cursor = '0';
  let removed = 0;
  do {
    const [next, keys] = await client.scan(cursor, 'MATCH', `${prefix}*`, 'COUNT', 500);
    cursor = next;
    if (keys.length > 0) removed += await client.unlink(...keys);
  } while (cursor !== '0');
  return removed;
}

/**
 * A fresh key prefix for one test (file / suite). The code under test must put every
 * key under it; `cleanup` removes them and closes the connection.
 */
export async function createKeyPrefix(options = {}) {
  const prefix = uniqueKeyPrefix(options.namespace);
  const { client, url } = await openKvs(options);
  let closed = false;
  return {
    prefix,
    url,
    cleanup: async () => {
      if (closed) return 0;
      try {
        return await deleteKeysUnder(client, prefix);
      } finally {
        closed = true;
        client.disconnect();
      }
    },
  };
}
