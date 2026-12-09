import { createKeyPrefix } from './kvs.js';
import { createTestDatabase, ensureTemplate } from './postgres.js';

function lazy(label, read) {
  return () => {
    const value = read();
    if (value === undefined) throw new Error(`${label} is used before its before-hook ran (or the hook failed)`);
    return value;
  };
}

/**
 * Registers before / after hooks that create a throwaway database (from the migrated
 * template when `template: { key, migrate }` is given) and drop it. `hooks` is
 * `{ before, after }` of the test runner: vitest's beforeAll / afterAll, or node:test's
 * before / after. Without TEST_DATABASE_URL the before-hook fails (no skip).
 */
export function useTestDatabase(hooks, options = {}) {
  let db;
  hooks.before(async () => {
    const template = options.template ? await ensureTemplate({ ...options, ...options.template }) : undefined;
    db = await createTestDatabase({ ...options, template });
  });
  hooks.after(async () => {
    await db?.drop();
  });
  const url = lazy('the test database', () => db?.url);
  const name = lazy('the test database', () => db?.name);
  return { get url() { return url(); }, get name() { return name(); } };
}

/** Registers hooks that give a fresh KVS key prefix and remove its keys afterwards. */
export function useKeyPrefix(hooks, options = {}) {
  let handle;
  hooks.before(async () => {
    handle = await createKeyPrefix(options);
  });
  hooks.after(async () => {
    await handle?.cleanup();
  });
  const prefix = lazy('the test key prefix', () => handle?.prefix);
  const url = lazy('the test key prefix', () => handle?.url);
  return { get prefix() { return prefix(); }, get url() { return url(); } };
}
