import assert from "node:assert/strict";
import { copyFileSync, existsSync, mkdtempSync, statSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import test from "node:test";
import { tryAcquireLock } from "../src/file-lock.mjs";
import { JobStore } from "../src/job-store.mjs";
import { BlobIntegrityError, decodeBlob, encodeBlob } from "../src/pull-request-blobs.mjs";
import { RETENTION_DAYS, isPast, pullRequestOrigin, retentionCutoffs } from "../src/retention/retention-policy.mjs";
import { startRetentionSchedule } from "../src/retention/retention-schedule.mjs";
import { parseRetentionToolArgs, runRetentionTool } from "../src/retention/state-retention-tool.mjs";
import { identifiersRemoved, scrubIdentifiers } from "../src/retention/pull-request-retention.mjs";
import { LocalPrStore } from "../src/state-store.mjs";
import { workerPresencePath } from "../src/worker-spawn.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

// 保存期間 (spec/feature/state-retention.md) の部品と、運用者の道具・サーバの時計。
// DB の実装ごとの振る舞いは test/shared/revisor-retention-contract.mjs。

const DAY = 86_400_000;

function fixture(t) {
  const directory = mkdtempSync(join(tmpdir(), "revisor-retention-"));
  t.after(() => removeFixture(directory));
  return { directory, path: join(directory, "revisor.db") };
}

function rawTables(path) {
  const database = new DatabaseSync(path, { readOnly: true });
  try {
    return database.prepare("SELECT name FROM sqlite_master WHERE type = 'table'").all().map((row) => row.name);
  } finally {
    database.close();
  }
}

/** 古い版の Revisor の DB: 塊は版 1 の text の表にあり、新しい表はまだ無い。 */
async function legacyDatabase(t, { updatedAt }) {
  const { directory, path } = fixture(t);
  let clock = Date.parse(updatedAt);
  const store = new LocalPrStore({ path, now: () => new Date(clock += 1).toISOString() });
  const created = await store.createPullRequest({
    repository: "LUDIARS/Product", title: "t", body: "b", author: "a", headRef: "h", baseRef: "main",
    headSha: "c".repeat(40), baseSha: "d".repeat(40),
  });
  await store.close();
  const jobs = new JobStore({ path });
  await jobs.ready();
  await jobs.close();
  const database = new DatabaseSync(path);
  try {
    database.exec("DROP TABLE pull_request_blobs");
    database.exec("UPDATE meta SET value = '1' WHERE key = 'pr_list_revision_schema'");
    database.prepare("INSERT INTO pull_request_anatomia (id, record) VALUES (?, ?)")
      .run(created.id, JSON.stringify({ quality: "x".repeat(50_000) }));
  } finally {
    database.close();
  }
  return { directory, path, id: created.id };
}

test("the retention periods are the owner's decision D8", () => {
  assert.deepEqual(
    { ...RETENTION_DAYS },
    {
      pullRequestBlobs: 90,
      pullRequestIdentifiers: 180,
      pullRequestRecords: 365,
      settledJobs: 30,
      pushHandoffs: 30,
      pushHandoffMarkers: 365,
      workerLog: 14,
    },
  );
  const cutoffs = retentionCutoffs(Date.parse("2026-12-31T00:00:00.000Z"));
  assert.equal(cutoffs.pullRequestBlobs, "2026-10-02T00:00:00.000Z");
  assert.equal(cutoffs.settledJobs, "2026-12-01T00:00:00.000Z");
});

test("a PR's origin is its merge or close time, or else its last update", () => {
  assert.equal(pullRequestOrigin({ status: "merged", mergedAt: "2026-01-01", updatedAt: "2026-06-01" }), "2026-01-01");
  assert.equal(pullRequestOrigin({ status: "closed", closedAt: "2026-02-01", updatedAt: "2026-06-01" }), "2026-02-01");
  assert.equal(pullRequestOrigin({ status: "merged", updatedAt: "2026-06-01" }), "2026-06-01");
  assert.equal(pullRequestOrigin({ status: "open", updatedAt: "2026-06-01", createdAt: "2026-01-01" }), "2026-06-01");
  assert.equal(pullRequestOrigin({ status: "open", createdAt: "2026-01-01" }), "2026-01-01");
  assert.equal(pullRequestOrigin({}), null);
  assert.equal(isPast(null, "2026-01-01"), false, "a record without a known origin is never expired");
});

test("scrubbing keeps the decision summary and leaves no identifier behind", () => {
  const record = {
    id: "pr", title: "Fix", status: "merged", checkStatus: "test_ok", author: "neco", sessionId: "s",
    noticeSessionId: "n", fastLaneRequestedBySessionId: "f", assignees: ["a"], reviewers: ["r"],
    body: "quoted", sourceLinks: [{ url: "u" }], bypassMerge: { reason: "why", actor: "op" },
  };
  const scrubbed = scrubIdentifiers(record, "2026-12-01T00:00:00.000Z");
  const text = JSON.stringify(scrubbed);
  for (const value of ["neco", "\"s\"", "\"n\"", "\"f\"", "quoted", "\"op\""]) assert.equal(text.includes(value), false, value);
  assert.deepEqual([scrubbed.title, scrubbed.status, scrubbed.checkStatus, scrubbed.bypassMerge.reason], ["Fix", "merged", "test_ok", "why"]);
  assert.equal(identifiersRemoved(scrubbed), true);
  assert.equal(Object.hasOwn(scrubIdentifiers({ id: "x" }, "t"), "author"), false, "absent fields are not invented");
});

test("a blob round-trips through gzip and refuses a wrong hash or encoding", () => {
  const value = { text: "\u0000 \r\n \u{1F600}", list: [1, 2, 3] };
  const encoded = encodeBlob(value);
  assert.equal(encoded.encoding, "gzip");
  assert.equal(encoded.rawBytes, Buffer.byteLength(JSON.stringify(value)));
  assert.deepEqual(decodeBlob(encoded), value);
  assert.throws(() => decodeBlob({ ...encoded, sha256: "0".repeat(64) }), BlobIntegrityError);
  assert.throws(() => decodeBlob({ ...encoded, encoding: "brotli" }), BlobIntegrityError);
});

test("the operator tool needs an explicit database and refuses to write without the service stopped", () => {
  assert.throws(() => parseRetentionToolArgs([]), /usage/);
  assert.throws(() => parseRetentionToolArgs(["report"]), /--db is required/);
  assert.throws(() => parseRetentionToolArgs(["apply", "--db", "x.db"]), /--service-stopped/);
  assert.throws(() => parseRetentionToolArgs(["vacuum", "--db", "x.db", "--service-stopped"]), /--backup/);
  assert.throws(() => parseRetentionToolArgs(["report", "--db", "x.db", "--now", "soon"]), /ISO time/);
  assert.equal(parseRetentionToolArgs(["report", "--db", "x.db", "--json"]).json, true);
});

test("report counts an old database without writing to it", async (t) => {
  const { path } = await legacyDatabase(t, { updatedAt: "2026-01-01T00:00:00.000Z" });
  const before = statSync(path).mtimeMs;
  const { result } = await runRetentionTool(["report", "--db", path, "--now", "2026-02-01T00:00:00.000Z"]);
  assert.equal(result.wouldRemove.legacyBlobsToConvert, 1);
  assert.equal(result.wouldRemove.blobsRemoved, 0);
  assert.equal(result.tables.pull_request_anatomia.rows, 1);
  assert.ok(result.tables.pull_request_anatomia.bytes > 50_000);
  assert.equal(rawTables(path).includes("pull_request_blobs"), false, "report does not create the new table");
  assert.equal(statSync(path).mtimeMs, before);
  const later = await runRetentionTool(["report", "--db", path, "--now", "2026-06-01T00:00:00.000Z"]);
  assert.equal(later.result.wouldRemove.blobsRemoved, 1);
  assert.doesNotMatch(JSON.stringify(later.result), /LUDIARS\/Product|quality/, "only counts and sizes come out");
});

test("apply moves the legacy blobs, applies the periods and leaves the file size to a manual vacuum", async (t) => {
  const { directory, path, id } = await legacyDatabase(t, { updatedAt: "2026-01-01T00:00:00.000Z" });
  const { result } = await runRetentionTool(["apply", "--db", path, "--service-stopped", "--now", "2026-02-01T00:00:00.000Z"]);
  assert.equal(result.removed.legacyBlobsConverted, 1);
  assert.equal(result.removed.legacyBlobsRemaining, 0);
  assert.equal(result.tables.pull_request_blobs.rows, 1);
  assert.ok(result.tables.pull_request_blobs.bytes < 1_000, "the repetitive analysis compresses well");
  const store = new LocalPrStore({ path });
  t.after(() => store.close());
  assert.equal((await store.getPullRequest(id)).anatomia.quality.length, 50_000);

  assert.ok(existsSync(join(directory, "revisor.db.worker.log")), "the worker log segment is started");
  await assert.rejects(runRetentionTool(["vacuum", "--db", path, "--service-stopped", "--backup", join(directory, "none.db")]),
    /take the backup first/);
  const backup = join(directory, "backup.db");
  copyFileSync(path, backup);
  const vacuumed = await runRetentionTool(["vacuum", "--db", path, "--service-stopped", "--backup", backup]);
  assert.ok(vacuumed.result.after.freeBytes <= vacuumed.result.before.freeBytes);
  assert.equal(vacuumed.result.after.walBytes, 0);
});

test("apply and vacuum refuse while a review worker is running", async (t) => {
  const { path } = await legacyDatabase(t, { updatedAt: "2026-01-01T00:00:00.000Z" });
  const release = tryAcquireLock(workerPresencePath(path));
  t.after(() => release?.());
  await assert.rejects(runRetentionTool(["apply", "--db", path, "--service-stopped"]), /review worker is running/);
});

test("the server's retention clock sweeps on demand, logs counts only and stops cleanly", async (t) => {
  const { path } = await legacyDatabase(t, { updatedAt: "2026-01-01T00:00:00.000Z" });
  const lines = [];
  const schedule = startRetentionSchedule({
    path,
    database: { kind: "sqlite" },
    initialDelayMs: 3_600_000,
    now: () => Date.parse("2026-06-01T00:00:00.000Z"),
    log: (line) => lines.push(line),
  });
  t.after(() => schedule.stop());
  const result = await schedule.runOnce();
  assert.equal(result.blobsRemoved, 1, "the 150-day-old analysis is dropped instead of being moved");
  assert.equal(result.legacyBlobsRemaining, 0);
  assert.equal(lines.length, 1);
  assert.match(lines[0], /^Revisor retention: pullRequestsDeleted=0 /);
  assert.doesNotMatch(lines[0], /LUDIARS\/Product|pr-|quality/);
  await schedule.stop();
  assert.equal(await schedule.runOnce(), null, "a stopped clock does nothing");
});

test("a failed sweep is logged and retried next time instead of crashing the server", async () => {
  const lines = [];
  let attempts = 0;
  const schedule = startRetentionSchedule({
    path: "unused",
    database: { kind: "sqlite" },
    initialDelayMs: 3_600_000,
    prepare: async () => {
      attempts += 1;
      throw new Error("database busy");
    },
    log: (line) => lines.push(line),
  });
  try {
    assert.equal(await schedule.runOnce(), null);
    assert.equal(await schedule.runOnce(), null);
    assert.equal(attempts, 2);
    assert.deepEqual(lines, ["Revisor retention failed: database busy", "Revisor retention failed: database busy"]);
  } finally {
    await schedule.stop();
  }
});
