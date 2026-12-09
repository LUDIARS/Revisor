import { DATABASE_URL_ENV, requireTestEnv } from './env.js';
import { parseTestUrl, withDatabase } from './guard.js';
import { createdAtOf, ident, templateName, uniqueDatabaseName } from './names.js';

const CREATE_OPTIONS = "TEMPLATE template0 ENCODING 'UTF8' LOCALE_PROVIDER builtin BUILTIN_LOCALE 'C.UTF-8' LOCALE 'C'";
const READY = 'ready';
const SOURCE_IN_USE = '55006';
const sleep = (ms) => new Promise((done) => setTimeout(done, ms));

async function loadDriver(driver) {
  if (driver) return driver;
  try {
    return (await import('postgres')).default;
  } catch {
    throw new Error('the postgres package (postgres.js) is needed for test databases; add it to devDependencies');
  }
}

function resolveUrl(options) {
  const url = options.url ?? requireTestEnv(DATABASE_URL_ENV, options.env);
  parseTestUrl(url, 'postgres');
  return url;
}

/** Only the SQLSTATE of a server error; never its message or detail (they can quote values). */
function describe(error) {
  return error && typeof error === 'object' && typeof error.code === 'string' ? `SQLSTATE ${error.code}` : 'connection error';
}

async function withAdmin(options, run) {
  const url = resolveUrl(options);
  const postgres = await loadDriver(options.postgres);
  const sql = postgres(url, { max: 1, idle_timeout: 0, connect_timeout: 10, prepare: false, onnotice: () => {}, connection: { application_name: 'ludiars-test-db' } });
  try {
    await assertTestRole(sql);
    return await run(sql, url);
  } finally {
    await sql.end({ timeout: 5 });
  }
}

/**
 * Refuses a role that is a superuser, lacks CREATEDB, or may read / write server files
 * or run server programs. The test role of pg-test and of the CI template has CREATEDB only.
 */
export async function assertTestRole(sql) {
  const [role] = await sql`
    SELECT r.rolsuper AS superuser, r.rolcreatedb AS createdb, r.rolcreaterole AS createrole,
      pg_has_role(current_user, 'pg_read_server_files', 'MEMBER') OR pg_has_role(current_user, 'pg_write_server_files', 'MEMBER')
        OR pg_has_role(current_user, 'pg_execute_server_program', 'MEMBER') AS server_access
    FROM pg_roles r WHERE r.rolname = current_user`;
  if (!role || role.superuser || role.createrole || role.server_access) throw new Error('refusing to run tests as a superuser or a role with more than CREATEDB');
  if (!role.createdb) throw new Error('the test role needs CREATEDB');
}

async function createFrom(sql, name, template) {
  const source = template ? `TEMPLATE ${ident(template)}` : CREATE_OPTIONS;
  for (let attempt = 0; ; attempt += 1) {
    try {
      await sql.unsafe(`CREATE DATABASE ${ident(name)} ${source}`);
      return;
    } catch (error) {
      // The template is copied only while nobody is connected to it.
      if (error?.code === SOURCE_IN_USE && attempt < 20) {
        await sleep(250);
        continue;
      }
      throw new Error(`could not create the test database (${describe(error)})`);
    }
  }
}

async function dropNamed(sql, name) {
  try {
    await sql.unsafe(`DROP DATABASE IF EXISTS ${ident(name)} WITH (FORCE)`);
  } catch (error) {
    throw new Error(`could not drop the test database (${describe(error)})`);
  }
}

/**
 * Creates a throwaway database (from `template` when given, else empty with builtin
 * C.UTF-8) and returns its URL and a `drop` that removes it, ending open sessions.
 */
export async function createTestDatabase(options = {}) {
  const name = uniqueDatabaseName();
  const url = await withAdmin(options, async (sql, adminUrl) => {
    await createFrom(sql, name, options.template);
    return withDatabase(adminUrl, name);
  });
  let dropped = false;
  return {
    name,
    url,
    drop: async () => {
      if (dropped) return;
      await dropTestDatabase(name, options);
      dropped = true;
    },
  };
}

/** Drops one database made by this tool (a `t_` or `tpl_` name only). */
export async function dropTestDatabase(name, options = {}) {
  if (createdAtOf(name) === null && !/^tpl_[a-z0-9_]{1,40}$/.test(name)) throw new Error('only databases made by @ludiars/test-db can be dropped');
  await withAdmin(options, (sql) => dropNamed(sql, name));
}

/**
 * Makes sure `tpl_<key>` exists with the migrations applied, and returns its name.
 * `migrate(url)` runs once per key and must close its connections before it returns.
 * Concurrent callers wait on an advisory lock; a template left half made (no ready mark)
 * is dropped and made again. Use a hash of the migrations as the key, so a changed
 * schema gets a new template.
 */
export async function ensureTemplate(options) {
  const name = templateName(options.key);
  if (typeof options.migrate !== 'function') throw new Error('ensureTemplate needs migrate(url)');
  return withAdmin(options, async (sql, adminUrl) => {
    await sql`SELECT pg_advisory_lock(hashtext(${name}))`;
    try {
      const [row] = await sql`SELECT shobj_description(oid, 'pg_database') AS note FROM pg_database WHERE datname = ${name}`;
      if (row?.note === READY) return name;
      if (row) await dropNamed(sql, name);
      await createFrom(sql, name);
      try {
        await options.migrate(withDatabase(adminUrl, name));
      } catch (error) {
        await dropNamed(sql, name);
        throw error;
      }
      await sql.unsafe(`COMMENT ON DATABASE ${ident(name)} IS '${READY}'`);
      return name;
    } finally {
      await sql`SELECT pg_advisory_unlock(hashtext(${name}))`;
    }
  });
}

/**
 * Drops `t_` databases older than `olderThanMs` (default 6 hours): what a killed test
 * run left behind. Templates are kept; they are reused by key.
 */
export async function sweepStaleDatabases(options = {}) {
  const olderThanMs = options.olderThanMs ?? 6 * 60 * 60 * 1000;
  const now = options.now ?? Date.now();
  return withAdmin(options, async (sql) => {
    const rows = await sql`SELECT datname FROM pg_database d JOIN pg_roles r ON r.oid = d.datdba WHERE r.rolname = current_user AND datname LIKE 't\\_%'`;
    const stale = rows.map((row) => row.datname).filter((name) => {
      const created = createdAtOf(name);
      return created !== null && now - created > olderThanMs;
    });
    for (const name of stale) await dropNamed(sql, name);
    return stale;
  });
}
