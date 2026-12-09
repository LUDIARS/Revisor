import assert from "node:assert/strict";
import test from "node:test";
import { inspect } from "node:util";
import { adoptDbCredentials, forgetDbCredentials } from "../src/db-credentials.mjs";
import { PostgresTarget, resolveDbTarget, SQLITE_TARGET } from "../src/db-target.mjs";

const URL_WITH_PASSWORD = "postgres://revisor_app:pw-secret@127.0.0.1:5433/revisor";

test("SQLite is the default and the explicit value", () => {
  assert.equal(resolveDbTarget({}), SQLITE_TARGET);
  assert.equal(resolveDbTarget({ REVISOR_DB_BACKEND: " SQLite " }), SQLITE_TARGET);
  assert.equal(resolveDbTarget({ REVISOR_DB_BACKEND: "", REVISOR_DATABASE_URL: URL_WITH_PASSWORD }), SQLITE_TARGET,
    "a URL alone does not switch the backend");
});

test("Postgres needs the URL and never falls back to SQLite", () => {
  assert.throws(() => resolveDbTarget({ REVISOR_DB_BACKEND: "postgres" }), /needs REVISOR_DATABASE_URL/);
  assert.throws(() => resolveDbTarget({ REVISOR_DB_BACKEND: "mysql" }), /must be 'sqlite' or 'postgres'/);
  const target = resolveDbTarget({ REVISOR_DB_BACKEND: "postgres", REVISOR_DATABASE_URL: URL_WITH_PASSWORD });
  assert.equal(target.kind, "postgres");
  assert.equal(target.connectionUrl(), URL_WITH_PASSWORD);
});

test("the URL adopted at the process entry is used when the env no longer has it", (t) => {
  t.after(forgetDbCredentials);
  const env = { REVISOR_DB_BACKEND: "postgres", REVISOR_DATABASE_URL: URL_WITH_PASSWORD };
  adoptDbCredentials(env);
  assert.equal(env.REVISOR_DATABASE_URL, undefined);
  assert.equal(resolveDbTarget(env).connectionUrl(), URL_WITH_PASSWORD);
});

test("a Postgres target does not show its URL", () => {
  const target = new PostgresTarget(URL_WITH_PASSWORD);
  for (const shown of [JSON.stringify(target), inspect(target, { showHidden: true, depth: 5 }), String(Object.keys(target)), `${target}`]) {
    assert.equal(shown.includes("pw-secret"), false);
  }
  assert.throws(() => new PostgresTarget(""), /needs a connection URL/);
});
