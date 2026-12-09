import { afterAll, beforeAll } from 'vitest';
import * as core from './hooks.js';

const hooks = { before: beforeAll, after: afterAll };

/** vitest: a throwaway database for this file (beforeAll / afterAll). */
export const useTestDatabase = (options) => core.useTestDatabase(hooks, options);
/** vitest: a fresh KVS key prefix for this file (beforeAll / afterAll). */
export const useKeyPrefix = (options) => core.useKeyPrefix(hooks, options);
