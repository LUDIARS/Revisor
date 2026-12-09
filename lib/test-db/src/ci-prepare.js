/**
 * GitHub Actions step of the workflow template (templates/github-actions-db-tests.yml).
 * Makes throwaway credentials inside the job, so no secret is stored in the repository
 * or in GitHub:
 *
 * 1. a random password for the test role and one for the test KVS user (masked in the log),
 * 2. the Postgres test role `ludiars_test` with CREATEDB only (as a SCRAM verifier),
 *    then a new random superuser password that is thrown away, so no step after this
 *    one can log in as a superuser,
 * 3. the Garnet ACL file (default user off, the test user by password hash only),
 * 4. TEST_DATABASE_URL and TEST_KVS_URL appended to $GITHUB_ENV for the next steps.
 *
 * Env: PG_ADMIN_URL (the service's superuser, loopback), PG_TEST_PORT_PUBLISHED (optional),
 * KVS_PORT (the port garnet is published on), GARNET_ACL_FILE, GITHUB_ENV.
 */
import { createHash, randomBytes } from 'node:crypto';
import { realpathSync } from 'node:fs';
import { appendFile, chmod, mkdir, writeFile } from 'node:fs/promises';
import { dirname } from 'node:path';
import { pathToFileURL } from 'node:url';
import { TEST_ACCOUNT } from './guard.js';
import { scramVerifier } from './scram.js';

export const KVS_PERMISSIONS = '+@all -@admin -@dangerous';

const password = () => randomBytes(32).toString('base64url');

function required(env, name) {
  const value = env[name];
  if (!value) throw new Error(`${name} is not set (see templates/github-actions-db-tests.yml)`);
  return value;
}

export function roleScript(testVerifier, superuser, superuserVerifier) {
  return [
    `CREATE ROLE ${TEST_ACCOUNT} LOGIN CREATEDB NOSUPERUSER NOCREATEROLE NOREPLICATION NOBYPASSRLS PASSWORD '${testVerifier}'`,
    `ALTER ROLE ${superuser} PASSWORD '${superuserVerifier}'`,
  ];
}

export function renderGarnetAcl(kvsPassword) {
  const hash = createHash('sha256').update(kvsPassword, 'utf8').digest('hex');
  return `user default off\nuser ${TEST_ACCOUNT} on #${hash} ${KVS_PERMISSIONS}\n`;
}

/** Runs the four steps; `deps` are replaced in the unit tests. */
export async function prepareCi(env = process.env, deps = {}) {
  const log = deps.log ?? ((line) => process.stdout.write(`${line}\n`));
  const adminUrl = new URL(required(env, 'PG_ADMIN_URL'));
  const kvsPort = Number(required(env, 'KVS_PORT'));
  const aclFile = required(env, 'GARNET_ACL_FILE');
  const githubEnv = required(env, 'GITHUB_ENV');
  if (!['127.0.0.1', 'localhost'].includes(adminUrl.hostname)) throw new Error('PG_ADMIN_URL must be a loopback address');
  if (!Number.isInteger(kvsPort) || kvsPort < 1 || kvsPort > 65535) throw new Error('KVS_PORT must be a port number');

  const pgPassword = password();
  const kvsPassword = password();
  for (const secret of [pgPassword, kvsPassword]) log(`::add-mask::${secret}`);

  const postgres = deps.postgres ?? (await import('postgres')).default;
  const sql = postgres(adminUrl.toString(), { max: 1, onnotice: () => {} });
  try {
    for (const statement of roleScript(scramVerifier(pgPassword), decodeURIComponent(adminUrl.username), scramVerifier(password()))) {
      await sql.unsafe(statement);
    }
  } finally {
    await sql.end({ timeout: 5 });
  }

  await mkdir(dirname(aclFile), { recursive: true });
  await writeFile(aclFile, renderGarnetAcl(kvsPassword), 'utf8');
  // Garnet in the container runs as a non-root user; the file holds a hash only.
  await chmod(aclFile, 0o644);

  const testDb = new URL(adminUrl);
  testDb.username = TEST_ACCOUNT;
  testDb.password = encodeURIComponent(pgPassword);
  testDb.pathname = '/postgres';
  const kvsUrl = `redis://${TEST_ACCOUNT}:${encodeURIComponent(kvsPassword)}@127.0.0.1:${kvsPort}`;
  await appendFile(githubEnv, `TEST_DATABASE_URL=${testDb.toString()}\nTEST_KVS_URL=${kvsUrl}\n`, 'utf8');
  log('test role, KVS ACL and TEST_DATABASE_URL / TEST_KVS_URL are ready');
}

const invokedDirectly = () => {
  try {
    return import.meta.url === pathToFileURL(realpathSync(process.argv[1] ?? '')).href;
  } catch {
    return false;
  }
};

if (invokedDirectly()) {
  prepareCi().catch((error) => {
    console.error(`[test-db ci-prepare] ${error instanceof Error ? error.message : String(error)}`);
    process.exit(1);
  });
}
