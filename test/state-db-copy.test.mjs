import assert from "node:assert/strict";
import { existsSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import test from "node:test";
import { SQLITE_TARGET } from "../src/db-target.mjs";
import { readBlob } from "../src/pull-request-blobs.mjs";
import { getMeta, openRevisorDb } from "../src/revisor-db.mjs";
import { COPY_TABLES, metaKeyRole } from "../src/state-copy/copy-schema.mjs";
import { SQLITE_SIDE } from "../src/state-copy/copy-sides.mjs";
import { compareScans, copyState, scanSource, scanState, verifyState } from "../src/state-copy/copy-engine.mjs";
import { rowDigest, TableDigest } from "../src/state-copy/row-digest.mjs";
import {
  COPY_URL_ENV,
  createSqliteTarget,
  parseStateCopyArgs,
  resolveCopyDatabase,
  runStateCopyTool,
  StateCopyToolError,
} from "../src/state-copy/state-copy-tool.mjs";
import { LocalPrStore } from "../src/state-store.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";
import { populateState } from "./helpers/state-copy-fixture.mjs";

// 写しの道具 (spec/feature/state-db-copy.md) の SQLite だけで確かめられる部分。 Postgres との間の
// 写しは test/db/state-db-copy-postgres.test.mjs (npm run test:db)。

function folder(t) {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-copy-"));
  t.after(() => removeFixture(directory));
  return directory;
}

async function populated(t) {
  const directory = folder(t);
  const path = join(directory, "revisor.db");
  const fixture = await populateState({ path, database: SQLITE_TARGET });
  return { directory, path, ...fixture };
}

async function open(t, path, options = {}) {
  const db = await openRevisorDb(path, { database: SQLITE_TARGET, ...options });
  t.after(() => db.close());
  return db;
}

const URL_BASE = "postgres://copy_operator:pw-for-test@127.0.0.1:5999";

test("the tool needs explicit places and refuses to write without the service stopped or a dry run", () => {
  assert.throws(() => parseStateCopyArgs([]), StateCopyToolError);
  assert.throws(() => parseStateCopyArgs(["scan"]), /--db is required/);
  assert.throws(() => parseStateCopyArgs(["copy", "--db", "x.db"]), /--target-database/);
  assert.throws(() => parseStateCopyArgs(["copy", "--db", "x.db", "--target-database", "work"]), /--service-stopped/);
  assert.throws(() => parseStateCopyArgs(["copy", "--db", "x.db", "--target-database", "work", "--dry-run", "--service-stopped"]), /either/);
  assert.throws(() => parseStateCopyArgs(["verify", "--db", "x.db", "--target-database", "work", "--dry-run"]), /does not write/);
  assert.throws(() => parseStateCopyArgs(["reverse", "--source-database", "work", "--dry-run"]), /--out/);
  assert.throws(() => parseStateCopyArgs(["reverse", "--out", "y.db", "--target-database", "work", "--dry-run"]), /--source-database/);
  assert.throws(() => parseStateCopyArgs(["scan", "--db", "x.db", "--url", "postgres://"]), /Unknown option/);
  const copy = parseStateCopyArgs(["copy", "--db", "x.db", "--target-database", "work", "--dry-run"]);
  assert.equal(copy.dryRun, true);
  assert.equal(copy.database, "work");
});

test("the connection URL comes from the env and must name the given work database", () => {
  const check = (env, name = "revisor_copy_work", options) => () => resolveCopyDatabase(env, name, options);
  const noUrl = (error) => error instanceof StateCopyToolError && !error.message.includes("pw-for-test");
  assert.throws(check({}), noUrl);
  assert.throws(check({ [COPY_URL_ENV]: "not a url" }), noUrl);
  assert.throws(check({ [COPY_URL_ENV]: `${URL_BASE}/` }), /must name/);
  assert.throws(check({ [COPY_URL_ENV]: `${URL_BASE}/other` }), (error) => /different database/.test(error.message) && noUrl(error));
  assert.throws(
    check({ [COPY_URL_ENV]: "postgres://ludiars_test:pw-for-test@127.0.0.1:5999/revisor_copy_work" }),
    (error) => /pg-test/.test(error.message) && noUrl(error),
    "the pg-test account is refused",
  );
  const url = `${URL_BASE}/revisor_copy_work`;
  assert.throws(check({ [COPY_URL_ENV]: url, REVISOR_DATABASE_URL: url }), /service's own database/);
  const target = resolveCopyDatabase({ [COPY_URL_ENV]: url }, "revisor_copy_work");
  assert.equal(target.kind, "postgres");
  assert.equal(JSON.stringify(target).includes("pw-for-test"), false);
});

test("the copied tables match the SQLite schema and both Postgres migrations", async (t) => {
  const { path } = await populated(t);
  const db = await open(t, path, { readOnly: true });
  for (const table of COPY_TABLES) {
    assert.deepEqual(await SQLITE_SIDE.describeTable(db, table.name), table.columns.map((column) => column.name), table.name);
  }
  const sql = ["0001_baseline.sql", "0002_pull_request_blobs.sql"]
    .map((name) => readFileSync(new URL(`../src/postgres/migrations/${name}`, import.meta.url), "utf8"))
    .join("\n");
  const pgType = { text: "text", int4: "integer", int8: "bigint", bytea: "bytea" };
  for (const table of COPY_TABLES) {
    const body = sql.match(new RegExp(`CREATE TABLE ${table.name} \\(([\\s\\S]*?)\\n\\);`))?.[1];
    assert.ok(body, `${table.name} is created by a migration`);
    const columns = body.split("\n")
      .map((line) => line.trim().replace(/,$/, ""))
      .filter((line) => /^[a-z_][a-z0-9_]* [a-z]/.test(line) && !line.startsWith("CONSTRAINT"))
      .map((line) => line.split(/\s+/).slice(0, 2));
    assert.deepEqual(columns, table.columns.map((column) => [column.name, pgType[column.type]]), table.name);
  }
});

test("every meta key a Revisor database writes has a decided role", async (t) => {
  const { path } = await populated(t);
  const db = await open(t, path, { readOnly: true });
  const keys = (await db.query("SELECT key FROM meta ORDER BY key")).map((row) => row.key);
  assert.deepEqual(keys.filter((key) => metaKeyRole(key) === null), []);
  assert.ok(keys.includes("retention.last_success_at"));
  assert.equal(metaKeyRole("retention.last_success_at"), "local_marker");
  assert.equal(metaKeyRole("pr_list_revision_schema"), "sqlite_shape_marker");
});

test("scan counts and hashes a clean database without writing and reports no issue", async (t) => {
  const { path } = await populated(t);
  const before = readFileSync(path);
  const { result, ok } = await runStateCopyTool(["scan", "--db", path]);
  assert.equal(ok, true);
  assert.equal(result.issues.total, 0);
  assert.equal(result.tables.pull_requests.rows, 5);
  assert.equal(result.tables.pull_request_blobs.rows, 10);
  assert.equal(result.tables.pull_request_anatomia.rows, 1);
  assert.equal(result.tables.jobs.rows, 3);
  assert.equal(result.tables.job_previous_reviews.rows, 1);
  assert.equal(result.tables.push_handoffs.rows, 1);
  assert.equal(result.tables.repositories.rows, 1);
  assert.match(result.tables.jobs.digest, /^[0-9a-f]{64}$/);
  assert.deepEqual(result.counters, { nextPullRequestNumber: 6, nextFastLaneSequence: 3 });
  assert.deepEqual(result.meta.notCopied.sort(), [
    "anatomia_split", "jobs_compacted_v1", "jobs_imported", "pr_list_revision_schema",
    "retention.last_success_at", "review_report_split", "state_imported",
  ]);
  assert.deepEqual(readFileSync(path), before, "scan does not write");
});

test("scan reports NUL, type, range, UTF-8 and meta problems by table, column, key and code only", async (t) => {
  const { path, pullRequests } = await populated(t);
  const raw = new DatabaseSync(path);
  try {
    raw.prepare("UPDATE pull_requests SET record = CAST(? AS TEXT) WHERE id = ?")
      .run(Buffer.from("{\"private-text\":\"a\u0000b\"}"), pullRequests[0].id);
    raw.exec("UPDATE pull_request_anatomia SET record = CAST(X'7B22FF227D' AS TEXT)");
    raw.exec("UPDATE jobs SET number = 'seven' WHERE id = 'job-001'");
    raw.exec("UPDATE jobs SET attempts = 3000000000 WHERE id = 'job-002'");
    raw.exec("UPDATE jobs SET fast_lane_sequence = 9007199254740993 WHERE id = 'job-003'");
    raw.exec("INSERT INTO meta (key, value) VALUES ('mystery', 'x')");
    raw.exec("DELETE FROM meta WHERE key = 'anatomia_split'");
    raw.exec("UPDATE meta SET value = '2' WHERE key = 'nextPullRequestNumber'");
  } finally {
    raw.close();
  }
  const { result, ok } = await runStateCopyTool(["scan", "--db", path, "--json"]);
  assert.equal(ok, false);
  const codes = result.issues.items.map((issue) => `${issue.table}.${issue.column}:${issue.code}`).sort();
  assert.deepEqual(codes, [
    "jobs.attempts:out_of_range",
    "jobs.fast_lane_sequence:out_of_range",
    "jobs.number:type_mismatch",
    "meta.key:counter_behind",
    "meta.key:sqlite_migration_pending",
    "meta.key:unknown_meta_key",
    "pull_request_anatomia.record:invalid_utf8",
    "pull_requests.record:nul_character",
  ]);
  const nul = result.issues.items.find((issue) => issue.code === "nul_character");
  assert.equal(nul.primaryKey, pullRequests[0].id);
  const printed = JSON.stringify(result);
  assert.equal(printed.includes("private-text"), false, "the report carries no value");
  assert.equal(printed.includes("seven"), false);
});

test("an old SQLite database whose one-time migrations have not run is refused with a reason", async (t) => {
  const directory = folder(t);
  const path = join(directory, "old.db");
  const raw = new DatabaseSync(path);
  raw.exec("CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)");
  raw.exec("CREATE TABLE pull_requests (id TEXT PRIMARY KEY, record TEXT NOT NULL)");
  raw.exec("CREATE TABLE jobs (id TEXT PRIMARY KEY, record TEXT NOT NULL)");
  raw.close();
  const { result, ok } = await runStateCopyTool(["scan", "--db", path]);
  assert.equal(ok, false);
  assert.ok(result.issues.items.some((issue) => issue.table === "jobs" && issue.code === "missing_column"));
  assert.ok(result.issues.items.some((issue) => issue.table === "pull_request_blobs" && issue.code === "missing_table"));
});

test("scan refuses a file that is not SQLite and never opens a default place", async (t) => {
  const directory = folder(t);
  const path = join(directory, "state.json");
  writeFileSync(path, "{}");
  await assert.rejects(runStateCopyTool(["scan", "--db", path]), /not a SQLite database/);
  await assert.rejects(runStateCopyTool(["scan", "--db", join(directory, "missing.db")]), /does not exist/);
  assert.equal(existsSync(join(directory, "missing.db")), false);
});

test("the copy engine copies every row, carries the counters and verifies the hashes", async (t) => {
  const { directory, path, pullRequests } = await populated(t);
  const targetPath = join(directory, "copy.db");
  await createSqliteTarget(targetPath);
  const source = await open(t, path, { readOnly: true });
  const target = await open(t, targetPath);
  const sourceRevision = Number(await getMeta(source, "pr_list_revision"));

  const result = await copyState({ source, target });
  assert.equal(result.outcome, "copied");
  assert.equal(result.committed, true);
  assert.equal(result.verification.ok, true);
  assert.equal(result.verification.mismatchTotal, 0);
  for (const table of COPY_TABLES) {
    assert.equal(result.verification.tables[table.name].match, true, table.name);
  }
  assert.deepEqual(result.verification.counters.nextPullRequestNumber, { source: 6, target: 6, match: true });
  assert.ok(result.target.prListRevision > sourceRevision, "the PR list revision moves past the source's");

  const verified = await verifyState({ source, target });
  assert.equal(verified.verification.ok, true);
  const reopened = await scanSource(target);
  assert.equal(reopened.issues.total, 0, "a target made by the app's own open has every SQLite marker and the final shape");

  const copiedStore = new LocalPrStore({ path: targetPath, database: SQLITE_TARGET, legacyPath: targetPath });
  t.after(() => copiedStore.close());
  const full = await copiedStore.getPullRequest(pullRequests[1].id);
  assert.equal(full.body, pullRequests[1].body, "the NUL escaped in JSON survives");
  assert.equal(full.reviewReport.attemptId, "job-attempt-1");
  assert.deepEqual(await readBlob(target, pullRequests[4].id, "anatomia"), { legacy: true }, "a leftover version 1 row is copied as is");
  const next = await copiedStore.createPullRequest({
    repository: "LUDIARS/Product", title: "after", body: "", headRef: "feat/after", baseRef: "main",
    headSha: "f".repeat(40), baseSha: "b".repeat(40),
  });
  assert.equal(next.number, 6, "numbering continues from the source counter");
});

test("a dry run verifies everything and leaves the target empty", async (t) => {
  const { directory, path } = await populated(t);
  const targetPath = join(directory, "copy.db");
  await createSqliteTarget(targetPath);
  const source = await open(t, path, { readOnly: true });
  const target = await open(t, targetPath);
  const result = await copyState({ source, target, dryRun: true });
  assert.equal(result.outcome, "dry_run_rolled_back");
  assert.equal(result.committed, false);
  assert.equal(result.verification.ok, true);
  for (const table of COPY_TABLES) assert.equal(await SQLITE_SIDE.countRows(target, table), 0, table.name);
  assert.equal(await getMeta(target, "nextPullRequestNumber"), null);
});

test("a source with problems writes nothing, and a non-empty target is refused", async (t) => {
  const { directory, path } = await populated(t);
  const raw = new DatabaseSync(path);
  raw.exec("UPDATE jobs SET number = 1.5 WHERE id = 'job-001'");
  raw.close();
  const targetPath = join(directory, "copy.db");
  await createSqliteTarget(targetPath);
  const source = await open(t, path, { readOnly: true });
  const target = await open(t, targetPath);
  const refused = await copyState({ source, target });
  assert.equal(refused.outcome, "refused_source_issues");
  assert.equal(refused.issues.byCode.type_mismatch, 1);
  assert.equal(await SQLITE_SIDE.countRows(target, COPY_TABLES.find((table) => table.name === "jobs")), 0);

  const clean = await populated(t);
  const cleanSource = await open(t, clean.path, { readOnly: true });
  await target.exec("INSERT INTO repositories (id, record) VALUES ('x', '{}')");
  await assert.rejects(copyState({ source: cleanSource, target }), (error) => error.code === "target_not_empty");
});

test("verification names the rows that differ by key and hash only", async (t) => {
  const { directory, path, pullRequests } = await populated(t);
  const targetPath = join(directory, "copy.db");
  await createSqliteTarget(targetPath);
  const source = await open(t, path, { readOnly: true });
  const target = await open(t, targetPath);
  await copyState({ source, target });
  await target.exec("UPDATE pull_requests SET record = ? WHERE id = ?", ["{\"changed\":true}", pullRequests[2].id]);
  await target.exec("DELETE FROM push_handoffs");
  await target.exec("INSERT INTO repositories (id, record) VALUES ('extra', '{}')");
  const { verification } = await verifyState({ source, target });
  assert.equal(verification.ok, false);
  const found = verification.mismatches.map((mismatch) => `${mismatch.table}:${mismatch.primaryKey}:${mismatch.code}`).sort();
  assert.deepEqual(found, [
    `pull_requests:${pullRequests[2].id}:digest_differs`,
    "push_handoffs:handoff-1:missing_in_target",
    "repositories:extra:unexpected_in_target",
  ]);
  assert.equal(JSON.stringify(verification).includes("changed"), false);
});

test("row and table hashes depend on values and keys, not on the driver's byte type or read order", () => {
  const table = COPY_TABLES.find((entry) => entry.name === "pull_request_blobs");
  const row = {
    pull_request_id: "p", kind: "anatomia", attempt_id: null, encoding: "gzip", sha256: "s",
    raw_bytes: 3, stored_bytes: 2, body: Buffer.from([1, 2]), updated_at: "t",
  };
  assert.equal(rowDigest(table, row), rowDigest(table, { ...row, body: new Uint8Array([1, 2]) }));
  assert.notEqual(rowDigest(table, row), rowDigest(table, { ...row, attempt_id: "" }), "null and empty differ");
  const forward = new TableDigest(table);
  const backward = new TableDigest(table);
  const other = { ...row, kind: "review_report" };
  forward.add(row);
  forward.add(other);
  backward.add(other);
  backward.add(row);
  assert.equal(forward.digest(), backward.digest());
});

test("scanState and compareScans agree with themselves on an untouched database", async (t) => {
  const { path } = await populated(t);
  const db = await open(t, path, { readOnly: true });
  const first = await db.transaction((q) => scanState(q, SQLITE_SIDE, { requireSqliteShape: true }), { mode: "read" });
  const second = await db.transaction((q) => scanState(q, SQLITE_SIDE, { withMetaChecks: false }), { mode: "read" });
  assert.equal(compareScans(first, second).ok, true);
  const summary = await scanSource(db);
  assert.equal(summary.issues.total, 0);
});
