// Postgres の台帳 (schema_migrations)・凍結の checksum・スキーマの指紋。
// テスト用のクラスタの TEST_DATABASE_URL が要る。 無ければ skip せずに失敗する。
import assert from "node:assert/strict";
import test from "node:test";
import postgres from "postgres";
import { PostgresTarget } from "../../src/db-target.mjs";
import { FROZEN_CHECKSUMS, revisorMigrations } from "../../src/postgres/migrations.mjs";
import { migrateRevisorSchema, RevisorSchemaError, verifyRevisorSchema } from "../../src/postgres/migrator.mjs";
import { EXPECTED_SCHEMA_FINGERPRINT, readSchemaShape, schemaFingerprint } from "../../src/postgres/schema-fingerprint.mjs";
import { openRevisorDb } from "../../src/revisor-db.mjs";
import { cleanupScope, postgresDatabase } from "../helpers/revisor-db-backend.mjs";

function connect(scope, url) {
  const sql = postgres(url, { max: 2, onnotice: () => {} });
  scope.track({ close: () => sql.end({ timeout: 5 }) });
  return sql;
}

async function emptyDatabase(t) {
  const scope = cleanupScope(t);
  const database = await postgresDatabase(scope, { migrated: false });
  return { scope, url: database.url, sql: connect(scope, database.url) };
}

test("a fresh database gets the baseline once and records its frozen checksum", async (t) => {
  const { sql } = await emptyDatabase(t);
  assert.deepEqual(await migrateRevisorSchema(sql), revisorMigrations().map((migration) => migration.version));
  assert.deepEqual(await migrateRevisorSchema(sql), [], "a second run applies nothing");
  const rows = Array.from(await sql`SELECT version, name, checksum FROM schema_migrations ORDER BY version`);
  assert.deepEqual(rows, revisorMigrations().map(({ version, name }) => ({ version, name, checksum: FROZEN_CHECKSUMS[version] })));
});

test("the migrated schema has the expected fingerprint", async (t) => {
  const { sql } = await emptyDatabase(t);
  await migrateRevisorSchema(sql).catch(() => {});
  const actual = await schemaFingerprint((text) => sql.unsafe(text));
  // 失敗したら、migration を足した後に EXPECTED_SCHEMA_FINGERPRINT をこの値へ書き換える。
  assert.equal(actual, EXPECTED_SCHEMA_FINGERPRINT, `schema fingerprint is now ${actual}`);
  const shape = await readSchemaShape((text) => sql.unsafe(text));
  for (const table of ["meta", "repositories", "pull_requests", "pull_request_anatomia",
    "pull_request_review_reports", "jobs", "job_previous_reviews", "push_handoffs", "pull_request_blobs", "schema_migrations"]) {
    assert.ok(shape.includes(`table\t${table}\tr`), `${table} is in the schema`);
  }
});

test("a database at version 1 with data gets version 2 and keeps its rows", async (t) => {
  const { sql } = await emptyDatabase(t);
  const [baseline] = revisorMigrations();
  await sql.unsafe(`CREATE TABLE schema_migrations (
    version integer PRIMARY KEY, name text NOT NULL, checksum text NOT NULL,
    applied_at timestamptz NOT NULL DEFAULT now())`);
  await sql.unsafe(baseline.sql).simple();
  await sql`INSERT INTO schema_migrations (version, name, checksum) VALUES (1, 'baseline', ${baseline.checksum})`;
  await sql`INSERT INTO pull_request_anatomia (id, record) VALUES ('pr-1', '{"a":1}')`;
  assert.deepEqual(await migrateRevisorSchema(sql), [2]);
  const [{ record }] = await sql`SELECT record FROM pull_request_anatomia WHERE id = 'pr-1'`;
  assert.equal(record, '{"a":1}', "version 2 leaves the version 1 rows for the application to move");
  const [{ storage }] = await sql`SELECT attstorage AS storage FROM pg_attribute
    WHERE attrelid = 'pull_request_blobs'::regclass AND attname = 'body'`;
  assert.equal(storage, "e", "the already compressed body is not compressed again by TOAST");
});

test("two processes opening a fresh database at once apply the baseline exactly once", async (t) => {
  const { scope, url } = await emptyDatabase(t);
  const left = connect(scope, url);
  const right = connect(scope, url);
  const applied = await Promise.all([migrateRevisorSchema(left), migrateRevisorSchema(right)]);
  assert.deepEqual(applied.flat().sort(), revisorMigrations().map((migration) => migration.version));
  const [{ count }] = await left`SELECT count(*)::int AS count FROM schema_migrations`;
  assert.equal(count, revisorMigrations().length);
});

test("an applied migration whose checksum changed is refused without touching the schema", async (t) => {
  const { sql } = await emptyDatabase(t);
  await migrateRevisorSchema(sql);
  await sql`UPDATE schema_migrations SET checksum = 'edited' WHERE version = 1`;
  await assert.rejects(migrateRevisorSchema(sql), (error) => error instanceof RevisorSchemaError && /frozen/.test(error.message));
});

test("a database migrated by a newer Revisor is refused", async (t) => {
  const { sql } = await emptyDatabase(t);
  await migrateRevisorSchema(sql);
  await sql`INSERT INTO schema_migrations (version, name, checksum) VALUES (9999, 'future', 'x')`;
  await assert.rejects(migrateRevisorSchema(sql), (error) => error instanceof RevisorSchemaError && /does not know/.test(error.message));
});

test("a schema changed outside the ledger is refused by its fingerprint", async (t) => {
  const { sql, url } = await emptyDatabase(t);
  await migrateRevisorSchema(sql);
  await sql`ALTER TABLE jobs ADD COLUMN drift text`;
  await assert.rejects(migrateRevisorSchema(sql), (error) => error instanceof RevisorSchemaError && /fingerprint/.test(error.message));
  await assert.rejects(openRevisorDb("unused", { database: new PostgresTarget(url) }), RevisorSchemaError);
});

test("a read-only open only verifies: it refuses an unmigrated database and cannot write", async (t) => {
  const { sql, url } = await emptyDatabase(t);
  await assert.rejects(verifyRevisorSchema(sql), RevisorSchemaError);
  await assert.rejects(openRevisorDb("unused", { database: new PostgresTarget(url), readOnly: true }), RevisorSchemaError);
  const [{ present }] = await sql`SELECT to_regclass('schema_migrations') IS NOT NULL AS present`;
  assert.equal(present, false, "verifying created nothing");
  await migrateRevisorSchema(sql);
  const db = await openRevisorDb("unused", { database: new PostgresTarget(url), readOnly: true });
  try {
    assert.equal((await db.query("SELECT value FROM meta WHERE key = ?", ["pr_list_revision"]))[0].value, "0");
    await assert.rejects(db.exec("INSERT INTO meta (key, value) VALUES (?, ?)", ["x", "y"]), { name: "RevisorDbError", code: "25006" });
  } finally {
    await db.close();
  }
});

test("opening through openRevisorDb migrates a fresh database", async (t) => {
  const { sql, url } = await emptyDatabase(t);
  const db = await openRevisorDb("unused", { database: new PostgresTarget(url) });
  try {
    assert.equal(db.kind, "postgres");
    const [{ version }] = await sql`SELECT max(version)::int AS version FROM schema_migrations`;
    assert.equal(version, revisorMigrations().at(-1).version);
  } finally {
    await db.close();
  }
});
