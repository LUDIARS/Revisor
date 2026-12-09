import assert from "node:assert/strict";
import { readdirSync, readFileSync } from "node:fs";
import { join, relative } from "node:path";
import test from "node:test";
import { inspect } from "node:util";
import { redactDbError, RevisorDbError } from "../src/db-error.mjs";

const SECRET = "value-from-a-row";

function driverError(overrides = {}) {
  // postgres.js の PostgresError と同じ項目を持つ偽物。
  const error = new Error(`duplicate key value violates unique constraint "meta_pkey" ${SECRET}`);
  Object.assign(error, {
    name: "PostgresError",
    severity: "ERROR",
    code: "23505",
    detail: `Key (key)=(${SECRET}) already exists.`,
    hint: SECRET,
    where: SECRET,
    schema_name: "public",
    table_name: "meta",
    column_name: "key",
    constraint_name: "meta_pkey",
    query: `INSERT INTO meta (key, value) VALUES ('${SECRET}', $1)`,
    parameters: [SECRET],
    ...overrides,
  });
  return error;
}

test("keeps only the code, table and constraint of a driver error", () => {
  const redacted = redactDbError(driverError());
  assert.ok(redacted instanceof RevisorDbError);
  assert.deepEqual(
    { code: redacted.code, table: redacted.table, constraint: redacted.constraint, backend: redacted.backend },
    { code: "23505", table: "meta", constraint: "meta_pkey", backend: "postgres" },
  );
  assert.equal(redacted.cause, undefined);
  const shown = [redacted.message, redacted.stack, inspect(redacted, { showHidden: true, depth: 5 }), JSON.stringify(redacted)].join("\n");
  assert.equal(shown.includes(SECRET), false);
  assert.equal(shown.includes("INSERT"), false);
  assert.match(redacted.message, /code 23505, table meta, constraint meta_pkey/);
});

test("drops identifiers and codes that are not plain names", () => {
  const redacted = redactDbError(driverError({ code: `2${SECRET}`, table_name: `"${SECRET}"`, constraint_name: "a b" }));
  assert.deepEqual([redacted.code, redacted.table, redacted.constraint], [null, null, null]);
  assert.match(redacted.message, /no error code/);
});

test("connection errors keep their code only", () => {
  const error = Object.assign(new Error(`connect ECONNREFUSED 127.0.0.1:5433 ${SECRET}`), { code: "ECONNREFUSED", address: "127.0.0.1" });
  const redacted = redactDbError(error);
  assert.equal(redacted.code, "ECONNREFUSED");
  assert.equal(redacted.message.includes(SECRET), false);
  assert.equal(redactDbError(redacted), redacted, "already redacted errors pass through");
  assert.equal(redactDbError(undefined).code, null);
});

function sourceFiles(directory) {
  return readdirSync(directory, { withFileTypes: true }).flatMap((entry) => {
    const path = join(directory, entry.name);
    return entry.isDirectory() ? sourceFiles(path) : entry.name.endsWith(".mjs") ? [path] : [];
  });
}

test("only the connection module loads the Postgres driver", () => {
  const root = new URL("../src", import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, "$1");
  const importers = sourceFiles(root)
    .filter((file) => /(?:from\s+|import\()\s*["']postgres["']/.test(readFileSync(file, "utf8")))
    .map((file) => relative(root, file).split("\\").join("/"));
  assert.deepEqual(importers, ["postgres/postgres-connection.mjs"]);
});

test("driver calls stay inside the Postgres modules that redact their errors", () => {
  const root = new URL("../src", import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, "$1");
  const callers = sourceFiles(root)
    .filter((file) => /\.unsafe\(|\.reserve\(\)/.test(readFileSync(file, "utf8")))
    .map((file) => relative(root, file).split("\\").join("/"))
    .sort();
  assert.deepEqual(callers, ["postgres/migrator.mjs", "postgres/postgres-revisor-db.mjs"]);
  for (const file of callers) {
    assert.match(readFileSync(join(root, file), "utf8"), /redactDbError/, `${file} redacts driver errors`);
  }
});
