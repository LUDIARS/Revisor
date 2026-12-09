export declare const DATABASE_URL_ENV: 'TEST_DATABASE_URL';
export declare const KVS_URL_ENV: 'TEST_KVS_URL';
export declare const TEST_ACCOUNT: 'ludiars_test';

export declare class MissingTestEnvError extends Error {
  readonly envName: string;
  constructor(name: string);
}
export declare function requireTestEnv(name: string, env?: NodeJS.ProcessEnv): string;
export declare function parseTestUrl(url: string, kind: 'postgres' | 'kvs'): URL;

export interface DatabaseOptions {
  /** Defaults to env TEST_DATABASE_URL. */
  url?: string;
  env?: NodeJS.ProcessEnv;
  /** postgres.js default export; loaded with import('postgres') when omitted. */
  postgres?: unknown;
}

export interface TestDatabase {
  name: string;
  url: string;
  drop(): Promise<void>;
}

export interface TemplateOptions {
  /** 1-40 of [a-z0-9_], for example a hash of the migrations. */
  key: string;
  /** Applies the migrations to the template; must close its connections before it resolves. */
  migrate(url: string): Promise<void>;
}

export declare function createTestDatabase(options?: DatabaseOptions & { template?: string }): Promise<TestDatabase>;
export declare function dropTestDatabase(name: string, options?: DatabaseOptions): Promise<void>;
export declare function ensureTemplate(options: DatabaseOptions & TemplateOptions): Promise<string>;
export declare function sweepStaleDatabases(options?: DatabaseOptions & { olderThanMs?: number; now?: number }): Promise<string[]>;

export interface KvsOptions {
  /** Defaults to env TEST_KVS_URL. */
  url?: string;
  env?: NodeJS.ProcessEnv;
  /** ioredis default export; loaded with import('ioredis') when omitted. */
  Redis?: unknown;
  /** Optional 1-32 of [a-z0-9_-] put after `test:`. */
  namespace?: string;
}

export interface KeyPrefix {
  /** `test:[<namespace>:]<run>:`; every key of the test goes under it. */
  prefix: string;
  url: string;
  /** Removes the keys under the prefix and closes the connection; returns how many were removed. */
  cleanup(): Promise<number>;
}

export declare function createKeyPrefix(options?: KvsOptions): Promise<KeyPrefix>;
export declare function openKvs(options?: KvsOptions): Promise<{ client: any; url: string }>;
export declare function deleteKeysUnder(client: any, prefix: string): Promise<number>;

export interface Hooks {
  before(fn: () => Promise<void>): unknown;
  after(fn: () => Promise<void>): unknown;
}

export interface UseTestDatabaseOptions extends DatabaseOptions {
  template?: TemplateOptions;
}

export interface TestDatabaseHandle { readonly url: string; readonly name: string }
export interface KeyPrefixHandle { readonly prefix: string; readonly url: string }

export declare function useTestDatabase(hooks: Hooks, options?: UseTestDatabaseOptions): TestDatabaseHandle;
export declare function useKeyPrefix(hooks: Hooks, options?: KvsOptions): KeyPrefixHandle;
