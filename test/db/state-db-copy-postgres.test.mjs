// 写しの道具 (spec/feature/state-db-copy.md) を、テスト用のクラスタの使い捨ての DB で回す。
// テスト用のクラスタの TEST_DATABASE_URL が要る。 無ければ skip せずに失敗する。
// 写す元は合成した SQLite (test/helpers/state-copy-fixture.mjs)。 本番の DB は使わない。
import assert from "node:assert/strict";
import { existsSync, mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import test from "node:test";
import postgres from "postgres";
import { PostgresTarget, SQLITE_TARGET } from "../../src/db-target.mjs";
import { JobStore } from "../../src/job-store.mjs";
import { openRevisorDb } from "../../src/revisor-db.mjs";
import { scanSource } from "../../src/state-copy/copy-engine.mjs";
import { COPY_TABLES, COUNTERS } from "../../src/state-copy/copy-schema.mjs";
import { COPY_URL_ENV, runStateCopyTool } from "../../src/state-copy/state-copy-tool.mjs";
import { LocalPrStore } from "../../src/state-store.mjs";
import { removeFixture } from "../helpers/fixture-cleanup.mjs";
import { cleanupScope, postgresDatabase } from "../helpers/revisor-db-backend.mjs";
import { populateState } from "../helpers/state-copy-fixture.mjs";

// テスト用のクラスタは pg-test のロールで入るので、そのロールを断る既定の守りをテストでだけ外す。
const TOOL_OPTIONS = Object.freeze({ refusedAccounts: [] });

async function setup(t) {
  const scope = cleanupScope(t);
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-copy-pg-"));
  scope.onDispose(() => removeFixture(directory));
  const path = join(directory, "revisor.db");
  const fixture = await populateState({ path, database: SQLITE_TARGET });
  const database = await postgresDatabase(scope);
  const env = { [COPY_URL_ENV]: database.url };
  const sql = postgres(database.url, { max: 2, onnotice: () => {} });
  scope.track({ close: () => sql.end({ timeout: 5 }) });
  const tool = (args) => runStateCopyTool(args, { env, ...TOOL_OPTIONS });
  return { scope, directory, path, database, env, sql, tool, ...fixture };
}

async function rowCounts(sql) {
  const counts = {};
  for (const table of COPY_TABLES) counts[table.name] = Number((await sql.unsafe(`SELECT count(*) AS count FROM ${table.name}`))[0].count);
  return counts;
}

async function sequenceStates(sql) {
  const states = {};
  for (const { sequence } of COUNTERS) {
    const [row] = await sql.unsafe(`SELECT last_value::text AS last_value, is_called FROM ${sequence}`);
    states[sequence] = { lastValue: Number(row.last_value), isCalled: row.is_called };
  }
  return states;
}

async function sqliteScan(path) {
  const db = await openRevisorDb(path, { database: SQLITE_TARGET, readOnly: true });
  try {
    return await scanSource(db);
  } finally {
    await db.close();
  }
}

test("copy fills an empty work database, sets the sequences and passes its own verification", async (t) => {
  const { path, database, sql, tool, scope, pullRequests } = await setup(t);
  const { result, ok } = await tool(["copy", "--db", path, "--target-database", database.name, "--service-stopped"]);
  assert.equal(ok, true);
  assert.equal(result.outcome, "copied");
  assert.equal(result.verification.ok, true);
  assert.equal(result.issues.total, 0);
  const counts = await rowCounts(sql);
  assert.deepEqual(counts, Object.fromEntries(Object.entries(result.source.tables).map(([name, table]) => [name, table.rows])));
  assert.deepEqual(await sequenceStates(sql), {
    revisor_pull_request_number_seq: { lastValue: 6, isCalled: false },
    revisor_fast_lane_seq: { lastValue: 3, isCalled: false },
  });
  const [revision] = await sql`SELECT value FROM meta WHERE key = 'pr_list_revision'`;
  assert.equal(Number(revision.value), result.target.prListRevision);
  assert.ok(result.target.prListRevision > result.source.prListRevision);
  assert.deepEqual((await sql`SELECT key FROM meta ORDER BY key`).map((row) => row.key), ["pr_list_revision"],
    "the SQLite-only markers are not copied");

  const verified = await tool(["verify", "--db", path, "--target-database", database.name]);
  assert.equal(verified.ok, true);

  // Revisor が写した DB をそのまま使える: 塊が読め、番号と fast の順番が続く。
  const target = new PostgresTarget(database.url);
  const store = scope.track(new LocalPrStore({ path, database: target }));
  const jobs = scope.track(new JobStore({ path, database: target }));
  const full = await store.getPullRequest(pullRequests[3].id);
  assert.equal(full.reviewReport.attemptId, "job-attempt-3");
  assert.equal(full.body, pullRequests[3].body);
  const created = await store.createPullRequest({
    repository: "LUDIARS/Product", title: "after", body: "", headRef: "feat/after", baseRef: "main",
    headSha: "f".repeat(40), baseSha: "b".repeat(40),
  });
  assert.equal(created.number, 6);
  const { job } = await jobs.enqueue({ localPrId: created.id, repository: "LUDIARS/Product", number: 6, headSha: "h6", reviewLane: "fast" });
  assert.equal(job.fastLaneSequence, 3);
});

test("a dry run leaves no rows and puts the sequences back", async (t) => {
  const { path, database, sql, tool } = await setup(t);
  const before = await sequenceStates(sql);
  const { result, ok } = await tool(["copy", "--db", path, "--target-database", database.name, "--dry-run"]);
  assert.equal(ok, true);
  assert.equal(result.outcome, "dry_run_rolled_back");
  assert.equal(result.verification.ok, true);
  assert.ok(Object.values(await rowCounts(sql)).every((count) => count === 0));
  assert.deepEqual(await sequenceStates(sql), before);
});

test("reverse writes a new SQLite file with the same rows and counters, and a dry run leaves no file", async (t) => {
  const { directory, path, database, tool } = await setup(t);
  await tool(["copy", "--db", path, "--target-database", database.name, "--service-stopped"]);

  const trial = join(directory, "trial.db");
  const dry = await tool(["reverse", "--out", trial, "--source-database", database.name, "--dry-run"]);
  assert.equal(dry.ok, true);
  assert.equal(dry.result.outcome, "dry_run_rolled_back");
  assert.equal(existsSync(trial), false);

  const out = join(directory, "restored.db");
  const { result, ok } = await tool(["reverse", "--out", out, "--source-database", database.name, "--service-stopped"]);
  assert.equal(ok, true);
  assert.equal(result.outcome, "copied");
  const original = await sqliteScan(path);
  const restored = await sqliteScan(out);
  assert.equal(restored.issues.total, 0, "the restored file has the SQLite markers and final shape");
  assert.deepEqual(
    Object.fromEntries(Object.entries(restored.tables).map(([name, table]) => [name, table.digest])),
    Object.fromEntries(Object.entries(original.tables).map(([name, table]) => [name, table.digest])),
  );
  assert.deepEqual(restored.counters, original.counters);
  await assert.rejects(tool(["reverse", "--out", out, "--source-database", database.name, "--service-stopped"]), /already exists/);
});

test("a NUL in the SQLite text is reported and nothing is written", async (t) => {
  const { path, database, sql, tool, pullRequests } = await setup(t);
  const raw = new DatabaseSync(path);
  raw.prepare("UPDATE pull_requests SET record = CAST(? AS TEXT) WHERE id = ?").run(Buffer.from("{\"a\":\"x\u0000y\"}"), pullRequests[0].id);
  raw.close();
  const { result, ok } = await tool(["copy", "--db", path, "--target-database", database.name, "--service-stopped"]);
  assert.equal(ok, false);
  assert.equal(result.outcome, "refused_source_issues");
  assert.deepEqual(result.issues.items, [{ table: "pull_requests", column: "record", primaryKey: pullRequests[0].id, code: "nul_character" }]);
  assert.ok(Object.values(await rowCounts(sql)).every((count) => count === 0));
});

test("a work database that already has rows is refused", async (t) => {
  const { path, database, sql, tool } = await setup(t);
  await sql`INSERT INTO repositories (id, record) VALUES ('present', '{}')`;
  await assert.rejects(tool(["copy", "--db", path, "--target-database", database.name, "--service-stopped"]), /target_not_empty/);
});

test("the pg-test role is refused unless a test lifts the guard", async (t) => {
  const { path, database, env } = await setup(t);
  await assert.rejects(runStateCopyTool(["copy", "--db", path, "--target-database", database.name, "--dry-run"], { env }), /pg-test/);
});

test("the copied tables match the Postgres columns and types", async (t) => {
  const { sql } = await setup(t);
  const pgType = { text: "text", int4: "integer", int8: "bigint", bytea: "bytea" };
  for (const table of COPY_TABLES) {
    const columns = await sql`SELECT column_name, data_type, is_nullable FROM information_schema.columns
      WHERE table_schema = current_schema() AND table_name = ${table.name} ORDER BY ordinal_position`;
    assert.deepEqual(
      columns.map((column) => [column.column_name, column.data_type, column.is_nullable === "YES"]),
      table.columns.map((column) => [column.name, pgType[column.type], column.nullable]),
      table.name,
    );
  }
});
