import type { KeyPrefixHandle, KvsOptions, TestDatabaseHandle, UseTestDatabaseOptions } from './index.js';

export declare function useTestDatabase(options?: UseTestDatabaseOptions): TestDatabaseHandle;
export declare function useKeyPrefix(options?: KvsOptions): KeyPrefixHandle;
