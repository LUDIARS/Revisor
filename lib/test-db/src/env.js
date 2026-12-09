/** Env holding the test cluster's Postgres URL (Vault secret, handed only to DB tests). */
export const DATABASE_URL_ENV = 'TEST_DATABASE_URL';
/** Env holding the test KVS URL (Vault secret, handed only to DB tests). */
export const KVS_URL_ENV = 'TEST_KVS_URL';

/**
 * Thrown when a DB test runs without its URL. A DB test never skips for this reason:
 * it fails and says how to run it.
 */
export class MissingTestEnvError extends Error {
  constructor(name) {
    super(
      `${name} is not set, so this DB test cannot run (it fails instead of skipping). ` +
      'Run it through Revisor (a registered test marked as needing a DB) or a service Excubitor starts, ' +
      'or in CI with the workflow template of @ludiars/test-db. Never point it at a production database.',
    );
    this.name = 'MissingTestEnvError';
    this.envName = name;
  }
}

/** Reads a test URL from the env, or throws MissingTestEnvError. */
export function requireTestEnv(name, env = process.env) {
  const value = env[name];
  if (typeof value !== 'string' || value.trim() === '') throw new MissingTestEnvError(name);
  return value;
}
