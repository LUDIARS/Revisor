import assert from "node:assert/strict";
import test from "node:test";
import { checkKeyPrefix, createKvsPort } from "../src/kvs/kvs-port.mjs";
import { KvsSchemaError } from "../src/kvs/kvs-schema.mjs";
import { fakeClient, FakeKvsServer, fakeSubscriber, settle } from "./helpers/fake-kvs.mjs";

// KVS へ出す口 (spec/feature/kvs-signals.md の SPEC-KVS-SIGNALS-PORT / SCHEMA)。
// 偽の KVS を注入して、許可リスト・TTL・接頭辞を口が守ることを確かめる。

const PR_ID = "0b5c6c1e-3f0e-4c55-9d7a-2a0f2b8f4e11";
const ORIGIN = "a1b2c3d4e5f60718";
const TOKEN = "f".repeat(32);

function setup({ prefix } = {}) {
  const server = new FakeKvsServer();
  const port = createKvsPort({
    client: fakeClient(server),
    subscriber: fakeSubscriber(server),
    ...(prefix ? { prefix } : {}),
  });
  return { server, port };
}

function assertNothingSent(server) {
  assert.deepEqual(server.commands, [], "a refused write sends nothing to the KVS");
}

test("every key goes under 'revisor:' and carries a TTL", async () => {
  const { server, port } = setup();
  assert.equal(await port.setString("workerPresence", null, TOKEN, { ttlMs: 30_000, onlyIfAbsent: true }), true);
  await port.writeHash("workerPool", null, { updatedAt: "2026-12-09T00:00:00.000Z", "review.running": 1 }, { ttlMs: 60_000 });
  await port.writeHash("reviewProgress", PR_ID, { stage: "review", phase: "started", at: "2026-12-09T00:00:00Z" }, { ttlMs: 60_000 });
  const keys = server.keys();
  assert.deepEqual(Object.keys(keys).sort(), [
    "revisor:review:progress:" + PR_ID,
    "revisor:worker:pool",
    "revisor:worker:presence",
  ]);
  for (const [key, ttl] of Object.entries(keys)) assert.ok(ttl !== null && ttl > 0, `${key} has a TTL`);
});

test("a write without a TTL, or with a TTL outside the kind's range, is refused", async () => {
  const { server, port } = setup();
  await assert.rejects(() => port.setString("workerPresence", null, TOKEN), KvsSchemaError);
  await assert.rejects(() => port.setString("workerPresence", null, TOKEN, { ttlMs: 0 }), KvsSchemaError);
  await assert.rejects(() => port.setString("workerPresence", null, TOKEN, { ttlMs: 3_600_000 }), KvsSchemaError);
  await assert.rejects(() => port.writeHash("workerPool", null, { "review.idle": 1 }, {}), KvsSchemaError);
  await assert.rejects(() => port.writeHash("workerPool", null, { "review.idle": 1 }, { ttlMs: 1.5 }), KvsSchemaError);
  await assert.rejects(() => port.extend("workerPresence", null, {}), KvsSchemaError);
  assertNothingSent(server);
});

test("fields outside the allow list and values of the wrong shape are refused", async () => {
  const { server, port } = setup();
  const ttl = { ttlMs: 60_000 };
  // 本文・リポジトリ名・人の名前に当たる項目は許可リストに無い。
  await assert.rejects(() => port.writeHash("workerPool", null, { repository: "LUDIARS/Product" }, ttl), /does not allow/);
  await assert.rejects(() => port.writeHash("reviewProgress", PR_ID, { stage: "review", body: "diff --git" }, ttl), /does not allow/);
  await assert.rejects(() => port.writeHash("reviewProgress", PR_ID, { stage: "free text" }, ttl), /wrong shape/);
  await assert.rejects(() => port.writeHash("workerPool", null, { "review.running": -1 }, ttl), /wrong shape/);
  await assert.rejects(() => port.writeHash("workerPool", null, {}, ttl), /at least one/);
  await assert.rejects(() => port.setString("workerPresence", null, "someone@example", { ttlMs: 30_000 }), /wrong shape/);
  // id は内部の ID (UUID) だけ。 人やリポジトリの名前はキーに入らない。
  await assert.rejects(() => port.writeHash("reviewProgress", "LUDIARS/Product#1", { stage: "review" }, ttl), /internal id/);
  await assert.rejects(() => port.writeHash("workerPool", "extra", { "review.idle": 1 }, ttl), /takes no id/);
  await assert.rejects(() => port.setString("anything", null, TOKEN, { ttlMs: 30_000 }), /Unknown KVS key kind/);
  await assert.rejects(() => port.writeHash("workerPresence", null, { a: 1 }, ttl), /not a hash key/);
  assertNothingSent(server);
});

test("pub/sub messages carry only the allowed fields", async () => {
  const { server, port } = setup();
  await assert.rejects(() => port.publish("prChanged", { pullRequestId: PR_ID, origin: ORIGIN, title: "x" }), /does not allow/);
  await assert.rejects(() => port.publish("prChanged", { origin: ORIGIN }), /needs the field 'pullRequestId'/);
  await assert.rejects(() => port.publish("prChanged", { pullRequestId: "LUDIARS/Product#1", origin: ORIGIN }), /wrong shape/);
  await assert.rejects(() => port.publish("jobsWake", { origin: ORIGIN, lane: "urgent" }), /wrong shape/);
  await assert.rejects(() => port.publish("chat", { origin: ORIGIN }), /Unknown KVS channel kind/);
  assertNothingSent(server);
  await port.publish("prChanged", { pullRequestId: PR_ID, origin: ORIGIN });
  assert.deepEqual(server.published, [{
    channel: "revisor:pr:changed",
    message: JSON.stringify({ pullRequestId: PR_ID, origin: ORIGIN }),
  }]);
});

test("a subscriber gets valid messages and never a message outside the allow list", async () => {
  const { server, port } = setup();
  const received = [];
  await port.subscribe("jobsWake", (message) => received.push(message));
  await settle();
  await port.publish("jobsWake", { origin: ORIGIN, lane: "fast" });
  // 別のものが同じ通り道に書いた、許可リストに合わないもの・JSON でないものは捨てる。
  server.publish("revisor:jobs:wake", JSON.stringify({ origin: ORIGIN, prompt: "text" }));
  server.publish("revisor:jobs:wake", "not json");
  await settle();
  assert.deepEqual(received, [{ origin: ORIGIN, lane: "fast" }]);
});

test("a hash is read back with only the allowed fields, counts as numbers", async () => {
  const { server, port } = setup();
  await port.writeHash("workerPool", null, { updatedAt: "2026-12-09T00:00:00.000Z", "tests.idle": 2 }, { ttlMs: 60_000 });
  server.hset("revisor:worker:pool", "stray", "value");
  assert.deepEqual(await port.readHash("workerPool", null), { updatedAt: "2026-12-09T00:00:00.000Z", "tests.idle": 2 });
  assert.equal(await port.readHash("reviewProgress", PR_ID), null);
});

test("rewriting a hash replaces it and puts the TTL back", async () => {
  const { server, port } = setup();
  await port.writeHash("workerPool", null, { "tests.idle": 2, "review.idle": 1 }, { ttlMs: 60_000 });
  await port.writeHash("workerPool", null, { "tests.idle": 1 }, { ttlMs: 30_000 });
  assert.deepEqual(server.hgetall("revisor:worker:pool"), { "tests.idle": "1" });
  assert.equal(server.keys()["revisor:worker:pool"], 30_000);
});

test("only 'revisor:' and the test tool's 'test:...:' prefixes are accepted", async () => {
  assert.equal(checkKeyPrefix("revisor:"), "revisor:");
  assert.equal(checkKeyPrefix("test:revisor:mf1a2b:123:deadbeef:"), "test:revisor:mf1a2b:123:deadbeef:");
  for (const prefix of ["", "concordia:", "revisor", "test:", "Test:x:", "revisor:extra:"]) {
    assert.throws(() => checkKeyPrefix(prefix), KvsSchemaError, prefix);
  }
  const { server, port } = setup({ prefix: "test:revisor:abc:1:00ff00ff:" });
  await port.setString("workerPresence", null, TOKEN, { ttlMs: 30_000 });
  await port.publish("workChanged", { origin: ORIGIN });
  assert.deepEqual(Object.keys(server.keys()), ["test:revisor:abc:1:00ff00ff:worker:presence"]);
  assert.equal(server.published[0].channel, "test:revisor:abc:1:00ff00ff:work:changed");
});

test("NX keeps the first holder and extend only renews an existing key", async () => {
  const { port } = setup();
  assert.equal(await port.setString("workerPresence", null, TOKEN, { ttlMs: 30_000, onlyIfAbsent: true }), true);
  assert.equal(await port.setString("workerPresence", null, "e".repeat(32), { ttlMs: 30_000, onlyIfAbsent: true }), false);
  assert.equal(await port.getString("workerPresence", null), TOKEN);
  assert.equal(await port.extend("workerPresence", null, { ttlMs: 30_000 }), true);
  assert.equal(await port.remove("workerPresence", null), true);
  assert.equal(await port.extend("workerPresence", null, { ttlMs: 30_000 }), false);
});

test("a subscription that could not be sent is sent again when the connection is back", async () => {
  const { server, port } = setup();
  server.down = true;
  const received = [];
  await port.subscribe("workChanged", (message) => received.push(message));
  await settle();
  server.down = false;
  assert.equal(await port.resubscribe(), 1);
  await port.publish("workChanged", { origin: ORIGIN });
  await settle();
  assert.deepEqual(received, [{ origin: ORIGIN }]);
});
