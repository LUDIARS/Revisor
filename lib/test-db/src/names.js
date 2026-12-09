import { randomBytes } from 'node:crypto';

const IDENT = /^[a-z_][a-z0-9_]{0,62}$/;
const DB_NAME = /^t_([0-9a-z]{1,11})_([0-9]{1,10})_([0-9a-f]{8})$/;
const TEMPLATE_KEY = /^[a-z0-9_]{1,40}$/;

/** Validates a Postgres identifier the tool puts into SQL (never quoted from user input). */
export function ident(name) {
  if (typeof name !== 'string' || !IDENT.test(name)) throw new Error('unexpected identifier for a test database');
  return name;
}

/** `t_<ms base36>_<pid>_<random hex>`: unique per call, and the creation time can be read back. */
export function uniqueDatabaseName(now = Date.now(), pid = process.pid) {
  return ident(`t_${now.toString(36)}_${pid}_${randomBytes(4).toString('hex')}`);
}

/** Creation time (ms) of a name made by uniqueDatabaseName, or null for any other name. */
export function createdAtOf(name) {
  const match = DB_NAME.exec(name);
  return match ? Number.parseInt(match[1], 36) : null;
}

/** `tpl_<key>`; the key is the caller's migration fingerprint (lowercase letters, digits, `_`). */
export function templateName(key) {
  if (typeof key !== 'string' || !TEMPLATE_KEY.test(key)) throw new Error('template key must be 1-40 of [a-z0-9_] (for example a hash of the migrations)');
  return ident(`tpl_${key}`);
}

/** `test:<ms base36>:<pid>:<random hex>:`, optionally with a namespace before the run id. */
export function uniqueKeyPrefix(namespace = '', now = Date.now(), pid = process.pid) {
  if (namespace && !/^[a-z0-9_-]{1,32}$/.test(namespace)) throw new Error('key prefix namespace must be 1-32 of [a-z0-9_-]');
  return `test:${namespace ? `${namespace}:` : ''}${now.toString(36)}:${pid}:${randomBytes(4).toString('hex')}:`;
}
