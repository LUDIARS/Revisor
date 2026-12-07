import assert from "node:assert/strict";
import { existsSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import test from "node:test";
import { JobStore } from "../src/job-store.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

function storeFixture() {
  const directory = mkdtempSync(join(tmpdir(), "revisor-jobs-"));
  let sequence = 0;
  return {
    directory,
    store: new JobStore({
      path: join(directory, "revisor.jobs.db"),
      createId: () => `job-${++sequence}`,
      now: () => new Date(1_700_000_000_000 + sequence * 1_000).toISOString(),
    }),
  };
}

function request(overrides = {}) {
  return {
    localPrId: "pr-1",
    repository: "LUDIARS/Product",
    number: 1,
    headSha: "aaa",
    ...overrides,
  };
}

test("an unsettled job for the same head is the run the caller asked for", async () => {
  const fixture = storeFixture();
  try {
    const first = await fixture.store.enqueue(request());
    const second = await fixture.store.enqueue(request());
    assert.equal(first.created, true);
    assert.equal(second.created, false);
    assert.equal(second.job.id, first.job.id);
    assert.equal((await fixture.store.state()).queued, 1);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("a forced re-review preserves settled history and creates a new same-head job", async () => {
  const fixture = storeFixture();
  try {
    const first = await fixture.store.enqueue(request());
    await fixture.store.claimNext();
    await fixture.store.settle(first.job.id, { status: "completed" });

    const unforced = await fixture.store.enqueue(request());
    assert.equal(unforced.created, false, "an unforced submit resolves to the settled run");

    const forced = await fixture.store.enqueue(request(), { force: true });
    assert.equal(forced.created, true);
    assert.notEqual(forced.job.id, first.job.id);
    assert.equal((await fixture.store.state()).queued, 1);
    assert.equal((await fixture.store.get(first.job.id)).status, "completed");
    assert.equal((await fixture.store.list()).length, 2);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("a forced re-review never doubles a job that is still running", async () => {
  const fixture = storeFixture();
  try {
    const first = await fixture.store.enqueue(request());
    await fixture.store.claimNext();

    const forced = await fixture.store.enqueue(request(), { force: true });
    assert.equal(forced.created, false, "force cannot start a second run of the same head");
    assert.equal(forced.job.id, first.job.id);
    assert.equal((await fixture.store.state()).running, 1);
    assert.equal((await fixture.store.state()).queued, 0);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("claiming is exclusive and records the holding process", async () => {
  const fixture = storeFixture();
  try {
    await fixture.store.enqueue(request());
    const claimed = await fixture.store.claimNext();
    assert.equal(claimed.status, "running");
    assert.equal(claimed.claimedPid, process.pid);
    assert.equal(await fixture.store.claimNext(), null, "a claimed job is not handed out twice");
  } finally {
    removeFixture(fixture.directory);
  }
});

test("a promoted queued job persists in the fast lane and is claimed before normal work", async () => {
  const fixture = storeFixture();
  try {
    await fixture.store.enqueue(request({ localPrId: "pr-normal", number: 1 }));
    await fixture.store.enqueue(request({ localPrId: "pr-fast", number: 2 }));
    const promoted = await fixture.store.promote("pr-fast");
    assert.equal(promoted.reviewLane, "fast");
    assert.equal(promoted.request.reviewLane, "fast");

    const reopened = new JobStore({ path: fixture.store.path });
    const claimed = await reopened.claimNext();
    assert.equal(claimed.localPrId, "pr-fast");
    assert.equal(claimed.reviewLane, "fast");
  } finally {
    removeFixture(fixture.directory);
  }
});

test("promotion joins the tail of the fast FIFO and is idempotent", async () => {
  const fixture = storeFixture();
  try {
    await fixture.store.enqueue(request({ localPrId: "pr-fast-first", number: 1, reviewLane: "fast" }));
    await fixture.store.enqueue(request({ localPrId: "pr-promoted", number: 2 }));
    const firstPromotion = await fixture.store.promote("pr-promoted");
    const secondPromotion = await fixture.store.promote("pr-promoted");
    assert.equal(secondPromotion.fastLaneEnteredAt, firstPromotion.fastLaneEnteredAt);
    assert.equal((await fixture.store.claimNext({ reviewLane: "fast" })).localPrId, "pr-fast-first");
    assert.equal((await fixture.store.claimNext({ reviewLane: "fast" })).localPrId, "pr-promoted");
  } finally {
    removeFixture(fixture.directory);
  }
});

test("promotion stays at the fast FIFO tail when every timestamp is identical", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-jobs-same-time-"));
  let id = 0;
  const store = new JobStore({
    path: join(directory, "jobs.json"),
    createId: () => `same-time-${++id}`,
    now: () => "2026-08-11T00:00:00.000Z",
  });
  try {
    const first = await store.enqueue(request({
      localPrId: "pr-fast-first",
      number: 1,
      reviewLane: "fast",
    }));
    await store.enqueue(request({ localPrId: "pr-promoted", number: 2 }));
    const promoted = await store.promote("pr-promoted");
    assert.ok(first.job.fastLaneSequence < promoted.fastLaneSequence);
    assert.equal((await store.claimNext({ reviewLane: "fast" })).localPrId, "pr-fast-first");
    assert.equal((await store.claimNext({ reviewLane: "fast" })).localPrId, "pr-promoted");
  } finally {
    removeFixture(directory);
  }
});

test("legacy v1 jobs migrate to the canonical standard lane on restart", async () => {
  const fixture = storeFixture();
  try {
    writeFileSync(fixture.store.path, JSON.stringify({
      version: 1,
      jobs: [{
        id: "legacy",
        key: "LUDIARS/Product#1@aaa",
        localPrId: "pr-legacy",
        request: request({ localPrId: "pr-legacy" }),
        status: "queued",
        attempts: 0,
        claimedPid: null,
        error: null,
        createdAt: "2026-08-01T00:00:00.000Z",
        updatedAt: "2026-08-01T00:00:00.000Z",
      }],
    }), "utf8");
    const [job] = await new JobStore({ path: fixture.store.path }).list();
    assert.equal(job.reviewLane, "standard");
    assert.equal(job.request.reviewLane, "standard");
  } finally {
    removeFixture(fixture.directory);
  }
});

test("imports a separately stored legacy queue without replacing its prior archive", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-jobs-legacy-archive-"));
  const path = join(directory, "revisor.db");
  const legacyPath = join(directory, "revisor.jobs.json");
  const previousArchive = `${legacyPath}.migrated`;
  const legacy = { version: 1, jobs: [] };
  try {
    writeFileSync(legacyPath, JSON.stringify(legacy), "utf8");
    writeFileSync(previousArchive, "older backup", "utf8");
    const store = new JobStore({ path, legacyPath });
    assert.deepEqual(await store.list(), []);
    assert.equal(readFileSync(previousArchive, "utf8"), "older backup");
    assert.equal(existsSync(`${legacyPath}.migrated.1`), true);
    assert.deepEqual(JSON.parse(readFileSync(`${legacyPath}.migrated.1`, "utf8")), legacy);
  } finally {
    removeFixture(directory);
  }
});

// ワーカーは短命なので「running なのに保持プロセスが居ない」がそのまま中断の証拠になる。
test("a job whose worker died is requeued until the attempt limit, then failed", async () => {
  const fixture = storeFixture();
  try {
    await fixture.store.enqueue(request({ reviewLane: "fast" }));
    // 保持者を「存在しない pid」に差し替えて、死んだワーカーを再現する。
    const die = async () => {
      const claimed = await fixture.store.claimNext();
      const database = new DatabaseSync(fixture.store.path);
      try {
        const raw = JSON.parse(
          database.prepare("SELECT record FROM jobs WHERE id = ?").get(claimed.id).record,
        );
        raw.claimedPid = 0x7fff_fffe;
        database
          .prepare("UPDATE jobs SET record = ? WHERE id = ?")
          .run(JSON.stringify(raw), claimed.id);
      } finally {
        database.close();
      }
      return claimed;
    };
    await die();
    const first = await fixture.store.reclaimAbandoned();
    assert.equal(first.requeued.length, 1);
    assert.equal(first.requeued[0].reviewLane, "fast");
    assert.equal(first.requeued[0].request.reviewLane, "fast");
    assert.equal(first.exhausted.length, 0);

    await die();
    const second = await fixture.store.reclaimAbandoned();
    assert.equal(second.requeued.length, 0, "the attempt limit stops the queue from self-feeding");
    assert.equal(second.exhausted.length, 1);
    assert.equal(second.exhausted[0].status, "failed");
    assert.match(second.exhausted[0].error, /revisor\.jobs\.db\.worker\.log/);
    assert.equal(second.exhausted[0].error.includes(fixture.directory), false);
    assert.equal((await fixture.store.state()).queued, 0);
  } finally {
    removeFixture(fixture.directory);
  }
});

// 2026-09-03: 保持プロセスが生きたまま審査が止まると reclaimAbandoned が拾えず、
// job が running のまま残って retry / close の双方が弾かれた (Concordia#1269)。
test("a stalled review job can be abandoned for its local PR", async () => {
  const fixture = storeFixture();
  try {
    await fixture.store.enqueue(request());
    const claimed = await fixture.store.claimNext();
    assert.equal(claimed.status, "running");
    assert.equal((await fixture.store.state()).running, 1);

    const abandoned = await fixture.store.abandonForLocalPr("pr-1", "stalled by hand");
    assert.equal(abandoned.length, 1);
    assert.equal(abandoned[0].status, "failed");
    assert.equal(abandoned[0].error, "stalled by hand");
    assert.equal(abandoned[0].claimedPid, null);
    assert.equal((await fixture.store.state()).running, 0);
    assert.equal((await fixture.store.state()).queued, 0);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("a late worker cannot overwrite a manually abandoned job", async () => {
  const fixture = storeFixture();
  try {
    await fixture.store.enqueue(request());
    const claimed = await fixture.store.claimNext();
    await fixture.store.abandonForLocalPr("pr-1", "stalled by hand");
    await fixture.store.enqueue(request(), { force: true });

    const settled = await fixture.store.settle(claimed.id, { status: "completed" });

    assert.equal(settled.status, "failed");
    assert.equal(settled.error, "stalled by hand");
    assert.equal((await fixture.store.get(claimed.id)).status, "failed");
  } finally {
    removeFixture(fixture.directory);
  }
});

test("abandoning leaves other local PRs and settled jobs untouched", async () => {
  const fixture = storeFixture();
  try {
    await fixture.store.enqueue(request());
    await fixture.store.enqueue(request({ localPrId: "pr-2", number: 2, headSha: "bbb" }));
    const settled = await fixture.store.claimNext();
    await fixture.store.settle(settled.id, { status: "completed" });

    const abandoned = await fixture.store.abandonForLocalPr(settled.localPrId, "stalled by hand");
    assert.deepEqual(abandoned, []);
    assert.equal((await fixture.store.get(settled.id)).status, "completed");
    assert.equal((await fixture.store.state()).queued, 1);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("abandoning requires a local PR id and a reason", async () => {
  const fixture = storeFixture();
  try {
    await assert.rejects(() => fixture.store.abandonForLocalPr("", "why"), /local PR id/);
    await assert.rejects(() => fixture.store.abandonForLocalPr("pr-1", " "), /reason/);
  } finally {
    removeFixture(fixture.directory);
  }
});

test("queue state lists jobs without the review input payload", async () => {
  const fixture = storeFixture();
  try {
    const previousReview = { reviewReport: { body: "x".repeat(10_000) } };
    const { job } = await fixture.store.enqueue(request({ previousReview, reviewLane: "fast" }));
    await fixture.store.enqueue(request({ localPrId: "pr-2", number: 2, headSha: "bbb" }));

    const state = await fixture.store.state();
    assert.equal(state.queued, 2);
    assert.equal(state.lanes.fast, 1);
    assert.equal(state.lanes.standard, 1);
    const listed = state.jobs.find((candidate) => candidate.id === job.id);
    // 表示に要るのはリポジトリ・番号・レーンだけ。 審査の入力本体は含めない。
    assert.deepEqual(listed.request, {
      localPrId: "pr-1",
      repository: "LUDIARS/Product",
      number: 1,
      reviewLane: "fast",
    });
    assert.equal(listed.status, "queued");
    assert.equal(listed.reviewLane, "fast");
    assert.ok(JSON.stringify(state).length < 2_000);
    // 入力が要る処理は 1 件ずつ読む。
    assert.deepEqual((await fixture.store.get(job.id)).request.previousReview, previousReview);
    // 状態表示で入力を読まなくても、確保は全体を返す (worker が審査に使う)。
    const claimed = await fixture.store.claimNext();
    assert.equal(claimed.id, job.id);
    assert.deepEqual(claimed.request.previousReview, previousReview);
  } finally {
    removeFixture(fixture.directory);
  }
});
