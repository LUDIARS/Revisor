import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import test from "node:test";
import { FROZEN_CHECKSUMS, migrationSetKey, revisorMigrations } from "../src/postgres/migrations.mjs";

test("every migration matches its frozen checksum (applied migrations are never edited)", () => {
  const migrations = revisorMigrations();
  assert.deepEqual(Object.keys(FROZEN_CHECKSUMS).map(Number), migrations.map((migration) => migration.version));
  for (const migration of migrations) {
    assert.equal(migration.checksum, FROZEN_CHECKSUMS[migration.version],
      `migration ${migration.version} changed; add a new migration instead of editing an applied one`);
    assert.equal(migration.checksum, createHash("sha256").update(migration.sql).digest("hex"));
  }
});

test("versions start at 1 with the baseline and have no gaps", () => {
  const migrations = revisorMigrations();
  assert.equal(migrations[0].name, "baseline");
  migrations.forEach((migration, index) => assert.equal(migration.version, index + 1));
});

test("the migration text is normalized to LF, so a CRLF checkout hashes the same", () => {
  for (const migration of revisorMigrations()) assert.equal(migration.sql.includes("\r"), false);
});

test("the template key fits @ludiars/test-db and follows the migrations", () => {
  assert.match(migrationSetKey(), /^[a-z0-9_]{1,40}$/);
  assert.equal(migrationSetKey(), migrationSetKey());
});

test("the baseline keeps the dialect decisions of the SQLite shape", () => {
  const { sql } = revisorMigrations()[0];
  assert.doesNotMatch(sql, /^\s+\w+ jsonb\b/m, "records stay text (jsonb refuses \\u0000 and reorders keys)");
  for (const table of ["meta", "repositories", "pull_requests", "pull_request_anatomia",
    "pull_request_review_reports", "jobs", "job_previous_reviews", "push_handoffs"]) {
    assert.match(sql, new RegExp(`CREATE TABLE ${table} \\(`));
  }
  assert.match(sql, /CREATE SEQUENCE revisor_pull_request_number_seq/);
  assert.match(sql, /CREATE SEQUENCE revisor_fast_lane_seq/);
});

test("version 2 adds the compressed blob table and leaves the version 1 text tables in place", () => {
  const { sql } = revisorMigrations()[1];
  assert.match(sql, /CREATE TABLE pull_request_blobs \(/);
  assert.match(sql, /\bbody bytea NOT NULL/);
  assert.match(sql, /PRIMARY KEY \(pull_request_id, kind\)/);
  assert.match(sql, /CREATE TRIGGER pr_list_revision_pull_request_blobs/);
  assert.doesNotMatch(sql, /DROP TABLE/, "the version 1 tables stay until the switch-over");
});
