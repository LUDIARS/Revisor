import { after, before } from 'node:test';
import * as core from './hooks.js';

const hooks = { before, after };

/** node:test: a throwaway database for this file (before / after). */
export const useTestDatabase = (options) => core.useTestDatabase(hooks, options);
/** node:test: a fresh KVS key prefix for this file (before / after). */
export const useKeyPrefix = (options) => core.useKeyPrefix(hooks, options);
