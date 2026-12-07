import assert from "node:assert/strict";
import { spawn, spawnSync } from "node:child_process";
import { existsSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import test from "node:test";
import { validateRepositoryRegistration } from "../src/local-contracts.mjs";
import { runLocalPrCommand } from "../src/local-pr-commands.mjs";
import { readRegisteredRepository } from "../src/revisor-db.mjs";
import { LocalPrStore } from "../src/state-store.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

test("persists a registered Augur timeout and lists the default for older records", async (t) => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-augur-registration-"));
  const path = join(directory, "state.db");
  const store = new LocalPrStore({ path });
  const reloaded = new LocalPrStore({ path });
  t.after(async () => {
    await reloaded.close();
    await store.close();
    removeFixture(directory);
  });
  const registration = {
    repository: "LUDIARS/Current",
    root_path: directory,
    test_cases: [{ name: "unit", command: "node", args: ["--test"] }],
  };
  await store.registerRepository(validateRepositoryRegistration({ ...registration, augur_block_timeout_ms: 3_600_000 }));
  const database = new DatabaseSync(path);
  try {
    database.prepare("INSERT INTO repositories (id, record) VALUES (?, ?)").run("legacy", JSON.stringify({
      id: "legacy", repository: "LUDIARS/Legacy", rootPath: directory, baseRef: "main", testCases: [],
    }));
  } finally {
    database.close();
  }
  const writes = [];
  await runLocalPrCommand(["repo", "list", "--json"], {
    stdout: { write: (value) => writes.push(value) },
    createContext: () => ({ store: reloaded }),
  });
  const timeouts = JSON.parse(writes.join(""))
    .map(({ repository, augurBlockTimeoutMs }) => [repository, augurBlockTimeoutMs]);
  assert.deepEqual(timeouts, [["LUDIARS/Current", 3_600_000], ["LUDIARS/Legacy", 1_800_000]]);
  assert.equal((await readRegisteredRepository(path, "LUDIARS/Legacy")).augurBlockTimeoutMs, 1_800_000);
  await reloaded.registerRepository(validateRepositoryRegistration(registration));
  assert.equal((await store.getRepository("LUDIARS/Current")).augurBlockTimeoutMs, 1_800_000);
});

test("projects an open PR for early QA while review is queued", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-"));
  const path = join(directory, "state.json");
  let id = 0;
  const store = new LocalPrStore({
    path,
    createId: () => `id-${++id}`,
    now: () => "2026-07-28T00:00:00.000Z",
  });
  try {
    await store.registerRepository({
      repository: "LUDIARS/Revisor",
      rootPath: "E:/Document/Ars/Revisor",
      baseRef: "main",
      testCases: [{ name: "unit" }],
    });
    const pullRequest = await store.createPullRequest({
      repository: "LUDIARS/Revisor",
      title: "Local PR",
      body: "",
      author: "neco",
      headRef: "feat/local",
      baseRef: "main",
      headSha: "a".repeat(40),
      baseSha: "b".repeat(40),
    });
    assert.deepEqual(await store.testWorkflowProducts(), [{
      repository: "LUDIARS/Revisor",
      pullRequestId: pullRequest.id,
      number: 1,
      title: "Local PR",
      status: "Open / In Review",
      checkStatus: "queued",
      qaMode: "early",
      headSha: "a".repeat(40),
      reviewedHeadSha: null,
      externalVerification: null,
      updatedAt: "2026-07-28T00:00:00.000Z",
    }]);
    await store.updatePullRequest(pullRequest.id, { checkStatus: "running" });
    assert.equal((await store.testWorkflowProducts())[0].status, "Open / In Review");
    await store.updatePullRequest(pullRequest.id, {
      checkStatus: "test_ok",
      reviewedHeadSha: "a".repeat(40),
    });
    assert.deepEqual(await store.testWorkflowProducts(), [{
      repository: "LUDIARS/Revisor",
      pullRequestId: pullRequest.id,
      number: 1,
      title: "Local PR",
      status: "Open / Test OK",
      checkStatus: "test_ok",
      qaMode: "approved",
      headSha: "a".repeat(40),
      reviewedHeadSha: "a".repeat(40),
      externalVerification: null,
      updatedAt: "2026-07-28T00:00:00.000Z",
    }]);
    const externalVerification = {
      source: "augur",
      headSha: "a".repeat(40),
      runId: "run-1",
      decision: "accept",
      by: "neco",
      at: "2026-08-23T00:00:00.000Z",
    };
    await store.updatePullRequest(pullRequest.id, { externalVerification });
    assert.deepEqual(
      (await store.testWorkflowProducts())[0].externalVerification,
      externalVerification,
    );
    const reloaded = new LocalPrStore({ path });
    assert.equal((await reloaded.getPullRequest(pullRequest.id)).checkStatus, "test_ok");
  } finally {
    removeFixture(directory);
  }
});

test("changes the list version for local and other-connection writes", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-list-version-"));
  const path = join(directory, "state.db");
  try {
    const storeModule = new URL("../src/state-store.mjs", import.meta.url).href;
    const script = `
      import assert from "node:assert/strict";
      import { LocalPrStore } from ${JSON.stringify(storeModule)};
      const first = new LocalPrStore({ path: process.env.REVISOR_LIST_VERSION_PATH });
      const second = new LocalPrStore({ path: process.env.REVISOR_LIST_VERSION_PATH });
      const before = await first.listVersion();
      await first.registerRepository({ repository: "LUDIARS/First", rootPath: "E:/First", baseRef: "main", testCases: [] });
      const afterLocalWrite = await first.listVersion();
      assert.notEqual(afterLocalWrite, before);
      await second.registerRepository({ repository: "LUDIARS/Second", rootPath: "E:/Second", baseRef: "main", testCases: [] });
      assert.notEqual(await first.listVersion(), afterLocalWrite);
    `;
    const result = spawnSync(process.execPath, ["--input-type=module", "--eval", script], {
      encoding: "utf8",
      env: { ...process.env, REVISOR_LIST_VERSION_PATH: path },
    });
    assert.equal(result.status, 0, result.stderr || result.stdout);
  } finally {
    removeFixture(directory);
  }
});

test("opens an existing database while another process holds it", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-active-db-"));
  const path = join(directory, "revisor.db");
  const storeModule = new URL("../src/state-store.mjs", import.meta.url).href;
  const holderScript = `
    import { LocalPrStore } from ${JSON.stringify(storeModule)};
    const store = new LocalPrStore({ path: process.env.REVISOR_ACTIVE_DB_PATH });
    await store.listPullRequests();
    process.stdout.write("ready\\n");
    setInterval(() => {}, 1_000);
  `;
  const holder = spawn(process.execPath, ["--input-type=module", "--eval", holderScript], {
    env: { ...process.env, REVISOR_ACTIVE_DB_PATH: path },
    stdio: ["ignore", "pipe", "pipe"],
  });
  const holderExited = new Promise((resolve) => holder.once("exit", resolve));
  try {
    await new Promise((resolve, reject) => {
      let output = "";
      const timeout = setTimeout(
        () => reject(new Error("database holder did not become ready")),
        10_000,
      );
      const rejectWithCleanup = (error) => {
        clearTimeout(timeout);
        reject(error);
      };
      holder.stdout.setEncoding("utf8");
      holder.stdout.on("data", (chunk) => {
        output += chunk;
        if (output.includes("ready\n")) {
          clearTimeout(timeout);
          resolve();
        }
      });
      holder.once("error", rejectWithCleanup);
      holder.once("exit", (code) => rejectWithCleanup(new Error(`database holder exited (${code})`)));
    });
    const clientScript = `
      import assert from "node:assert/strict";
      import { LocalPrStore } from ${JSON.stringify(storeModule)};
      const store = new LocalPrStore({ path: process.env.REVISOR_ACTIVE_DB_PATH });
      assert.deepEqual(await store.listPullRequests(), []);
    `;
    const client = spawnSync(process.execPath, ["--input-type=module", "--eval", clientScript], {
      encoding: "utf8",
      env: { ...process.env, REVISOR_ACTIVE_DB_PATH: path },
    });
    assert.equal(client.status, 0, client.stderr || client.stdout);
  } finally {
    if (holder.exitCode === null) holder.kill();
    await holderExited;
    removeFixture(directory);
  }
});

test("keeps the newest 50 lifecycle events on each pull request", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-events-"));
  const path = join(directory, "state.json");
  let tick = 0;
  const store = new LocalPrStore({
    path,
    createId: () => "pr-events",
    now: () => `2026-08-08T11:${String(tick++).padStart(2, "0")}:00.000Z`,
  });
  try {
    const pullRequest = await store.createPullRequest({
      repository: "LUDIARS/Revisor",
      title: "Event history",
      headRef: "feat/events",
      baseRef: "main",
      headSha: "a".repeat(40),
      baseSha: "b".repeat(40),
    });
    for (let index = 0; index < 55; index += 1) {
      await store.appendPullRequestEvent(pullRequest.id, {
        event: index === 54 ? "review_passed" : "review_queued",
        message: `event ${index}`,
        tone: index === 54 ? "ok" : "warn",
      });
    }
    const events = (await store.getPullRequest(pullRequest.id)).lifecycleEvents;
    assert.equal(events.length, 50);
    assert.equal(events[0].message, "event 5");
    assert.equal(events[49].event, "review_passed");
    assert.equal(events[49].tone, "ok");
  } finally {
    removeFixture(directory);
  }
});

test("early QA ignores legacy draft metadata but excludes settled reviews that need action", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-"));
  const path = join(directory, "state.json");
  let id = 0;
  const store = new LocalPrStore({
    path,
    createId: () => `id-${++id}`,
    now: () => "2026-08-04T00:00:00.000Z",
  });
  try {
    await store.registerRepository({
      repository: "LUDIARS/Revisor",
      rootPath: "E:/Document/Ars/Revisor",
      baseRef: "main",
      testCases: [],
    });
    const draft = await store.createPullRequest({
      repository: "LUDIARS/Revisor",
      title: "Draft",
      draft: true,
      headSha: "a".repeat(40),
    });
    assert.equal((await store.testWorkflowProducts())[0].pullRequestId, draft.id);
    await store.updatePullRequest(draft.id, { checkStatus: "action_required" });
    assert.deepEqual(await store.testWorkflowProducts(), []);
  } finally {
    removeFixture(directory);
  }
});

test("numbers pull requests from one global sequence across repositories", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-"));
  const path = join(directory, "state.json");
  let id = 0;
  const store = new LocalPrStore({
    path,
    createId: () => `id-${++id}`,
    now: () => "2026-08-03T00:00:00.000Z",
  });
  try {
    for (const repository of ["LUDIARS/Revisor", "LUDIARS/Concordia"]) {
      await store.registerRepository({
        repository,
        rootPath: `E:/Document/Ars/${repository.split("/")[1]}`,
        baseRef: "main",
        testCases: [],
      });
    }
    const first = await store.createPullRequest({
      repository: "LUDIARS/Revisor",
      title: "one", body: "", author: "neco",
      headRef: "feat/a", baseRef: "main",
      headSha: "a".repeat(40), baseSha: "b".repeat(40),
    });
    const second = await store.createPullRequest({
      repository: "LUDIARS/Concordia",
      title: "two", body: "", author: "neco",
      headRef: "feat/b", baseRef: "main",
      headSha: "c".repeat(40), baseSha: "d".repeat(40),
    });
    const third = await store.createPullRequest({
      repository: "LUDIARS/Revisor",
      title: "three", body: "", author: "neco",
      headRef: "feat/c", baseRef: "main",
      headSha: "e".repeat(40), baseSha: "f".repeat(40),
    });
    // 別リポでも番号は共有 — Rv#n だけで PR が一意に特定できる。
    assert.deepEqual([first.number, second.number, third.number], [1, 2, 3]);
  } finally {
    removeFixture(directory);
  }
});

test("migrates a v1 per-repository numbered state to the global sequence", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-"));
  const path = join(directory, "state.json");
  try {
    const v1PullRequest = (number, repository, createdAt) => ({
      id: `${repository}-${number}`,
      number,
      repository,
      title: "t", body: "", author: "neco",
      draft: false, labels: [], assignees: [], reviewers: [],
      headRef: `feat/${number}`, baseRef: "main",
      headSha: "a".repeat(40), baseSha: "b".repeat(40),
      status: "open", checkStatus: "queued", mergeCommitSha: null,
      createdAt, updatedAt: createdAt,
    });
    writeFileSync(path, JSON.stringify({
      version: 1,
      repositories: [],
      pullRequests: [
        v1PullRequest(1, "LUDIARS/Revisor", "2026-08-01T00:00:00.000Z"),
        v1PullRequest(1, "LUDIARS/Concordia", "2026-08-01T01:00:00.000Z"),
        v1PullRequest(2, "LUDIARS/Revisor", "2026-08-01T02:00:00.000Z"),
      ],
    }), "utf8");
    const store = new LocalPrStore({ path, now: () => "2026-08-03T00:00:00.000Z" });
    const numbered = Object.fromEntries(
      (await store.listPullRequests()).map((pullRequest) => [pullRequest.id, pullRequest.number]),
    );
    assert.equal((await store.listPullRequests()).every((pullRequest) =>
      pullRequest.externalVerification === null), true);
    // createdAt 昇順で 1 から振り直す。
    assert.deepEqual(numbered, {
      "LUDIARS/Revisor-1": 1,
      "LUDIARS/Concordia-1": 2,
      "LUDIARS/Revisor-2": 3,
    });
    // 次の採番は移行後の連番から続く。
    const next = await store.createPullRequest({
      repository: "LUDIARS/Revisor",
      title: "four", body: "", author: "neco",
      headRef: "feat/next", baseRef: "main",
      headSha: "c".repeat(40), baseSha: "d".repeat(40),
    });
    assert.equal(next.number, 4);
  } finally {
    removeFixture(directory);
  }
});

test("imports a separately stored legacy state without replacing its prior archive", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-legacy-archive-"));
  const path = join(directory, "revisor.db");
  const legacyPath = join(directory, "revisor.state.json");
  const previousArchive = `${legacyPath}.migrated`;
  const legacy = {
    version: 2,
    nextPullRequestNumber: 1,
    repositories: [],
    pullRequests: [],
  };
  try {
    writeFileSync(legacyPath, JSON.stringify(legacy), "utf8");
    writeFileSync(previousArchive, "older backup", "utf8");
    const store = new LocalPrStore({ path, legacyPath });
    assert.deepEqual(await store.listPullRequests(), []);
    assert.equal(readFileSync(previousArchive, "utf8"), "older backup");
    assert.equal(existsSync(`${legacyPath}.migrated.1`), true);
    assert.deepEqual(JSON.parse(readFileSync(`${legacyPath}.migrated.1`, "utf8")), legacy);
  } finally {
    removeFixture(directory);
  }
});

test("emits identifier-only events after persisted PR changes", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-"));
  const path = join(directory, "state.json");
  const events = [];
  const store = new LocalPrStore({
    path,
    createId: () => "pr-event",
    now: () => "2026-08-05T00:00:00.000Z",
    onEvent: (event) => events.push(event),
  });
  try {
    const pullRequest = await store.createPullRequest({
      repository: "LUDIARS/Revisor",
      title: "realtime status", body: "must not enter the event", author: "neco",
      headRef: "feat/realtime", baseRef: "main",
      headSha: "a".repeat(40), baseSha: "b".repeat(40),
    });
    await store.updatePullRequest(pullRequest.id, { checkStatus: "running", error: "private output" });
    assert.deepEqual(events.map((event) => event.type), [
      "pull_request.created",
      "pull_request.updated",
    ]);
    assert.deepEqual(events.at(-1), {
      type: "pull_request.updated",
      pullRequestId: "pr-event",
      repository: "LUDIARS/Revisor",
      number: 1,
      status: "open",
      checkStatus: "running",
      updatedAt: "2026-08-05T00:00:00.000Z",
    });
    assert.equal("body" in events.at(-1), false);
    assert.equal("error" in events.at(-1), false);
  } finally {
    removeFixture(directory);
  }
});

// 2026-09-03: 8 プロセスが同時に state を作ると、 ファイルは存在するのにまだ SQLite
// ヘッダが書かれていない一瞬があり、 その空ファイルを「壊れた旧 JSON」と誤判定して
// state ごと unreadable にしていた (並行テストがフレーキーだった原因)。
test("treats an empty state file as a fresh database, not a corrupt legacy JSON", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-empty-"));
  const path = join(directory, "state.json");
  try {
    writeFileSync(path, "", "utf8");
    const store = new LocalPrStore({ path });
    assert.deepEqual(await store.listPullRequests(), []);
    // 空ファイルには退避すべき中身が無いので、 .migrated は作らない。
    assert.equal(existsSync(`${path}.migrated`), false);
  } finally {
    removeFixture(directory);
  }
});

// 中身のある壊れたファイルは従来どおり弾く。 黙って除けると本物の state を失う。
test("still refuses a non-empty state file that is not valid JSON", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-corrupt-"));
  const path = join(directory, "state.json");
  try {
    writeFileSync(path, "{ this is not json", "utf8");
    await assert.rejects(() => new LocalPrStore({ path }).listPullRequests(), /state is unreadable/);
    assert.equal(existsSync(`${path}.migrated`), false);
  } finally {
    removeFixture(directory);
  }
});

test("does not treat a whitespace-only legacy state as an empty database", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-whitespace-"));
  const path = join(directory, "state.json");
  try {
    writeFileSync(path, " \n", "utf8");
    await assert.rejects(
      () => new LocalPrStore({ path }).listPullRequests(),
      (error) => {
        assert.match(error.message, /state is unreadable/);
        assert.ok(error.cause instanceof SyntaxError);
        return true;
      },
    );
    assert.equal(existsSync(`${path}.migrated`), false);
  } finally {
    removeFixture(directory);
  }
});

test("refuses a pull request patch that waits inside the transaction", async () => {
  const directory = mkdtempSync(join(tmpdir(), "revisor-state-async-patch-"));
  const store = new LocalPrStore({ path: join(directory, "state.db"), createId: () => "pr-async-patch" });
  try {
    const pullRequest = await store.createPullRequest({
      repository: "LUDIARS/Revisor",
      title: "Async patch",
      headRef: "feat/async-patch",
      baseRef: "main",
      headSha: "a".repeat(40),
      baseSha: "b".repeat(40),
    });
    await assert.rejects(
      store.updatePullRequestWith(pullRequest.id, async () => ({ title: "changed" })),
      /synchronously inside the transaction/,
    );
    assert.equal((await store.getPullRequest(pullRequest.id)).title, "Async patch");
  } finally {
    await store.close();
    removeFixture(directory);
  }
});
