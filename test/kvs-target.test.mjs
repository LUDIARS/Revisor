import assert from "node:assert/strict";
import { inspect } from "node:util";
import test from "node:test";
import { forgetDbCredentials } from "../src/db-credentials.mjs";
import { KVS_DISABLED, KvsTarget, resolveKvsTarget } from "../src/kvs/kvs-target.mjs";
import { NO_KVS, openRevisorKvs } from "../src/kvs/revisor-kvs.mjs";

// KVS を使うかどうか (spec/feature/kvs-signals.md の SPEC-KVS-SIGNALS-TARGET)。

const URL_WITH_PASSWORD = "redis://revisor:pw-for-test@127.0.0.1:1";

test("the KVS is off unless REVISOR_KVS=on, even when the URL is present", () => {
  assert.equal(resolveKvsTarget({}), KVS_DISABLED);
  assert.equal(resolveKvsTarget({ REVISOR_KVS: "off", REVISOR_KVS_URL: URL_WITH_PASSWORD }), KVS_DISABLED);
  assert.equal(resolveKvsTarget({ REVISOR_KVS_URL: URL_WITH_PASSWORD }), KVS_DISABLED);
});

test("REVISOR_KVS=on needs the URL and keeps it out of JSON and inspect", (t) => {
  t.after(forgetDbCredentials);
  assert.throws(() => resolveKvsTarget({ REVISOR_KVS: "on" }), /needs REVISOR_KVS_URL/);
  assert.throws(() => resolveKvsTarget({ REVISOR_KVS: "yes" }), /must be 'on' or 'off'/);
  const target = resolveKvsTarget({ REVISOR_KVS: "ON", REVISOR_KVS_URL: URL_WITH_PASSWORD });
  assert.ok(target instanceof KvsTarget);
  assert.equal(target.connectionUrl(), URL_WITH_PASSWORD);
  assert.equal(JSON.stringify(target), JSON.stringify({ kind: "kvs" }));
  assert.equal(inspect(target).includes("pw-for-test"), false);
});

test("without the KVS, openRevisorKvs connects to nothing and returns the no-op KVS", async () => {
  let connected = false;
  const kvs = await openRevisorKvs({ env: {}, connect: async () => { connected = true; } });
  assert.equal(kvs, NO_KVS);
  assert.equal(connected, false);
  assert.equal(kvs.enabled, false);
  assert.equal(await kvs.call("anything", () => { throw new Error("not called"); }, "fallback"), "fallback");
});

test("a prefix other than 'revisor:' or a test prefix is refused before connecting", async () => {
  let connected = false;
  await assert.rejects(() => openRevisorKvs({
    target: new KvsTarget(URL_WITH_PASSWORD),
    prefix: "concordia:",
    connect: async () => { connected = true; },
  }), /must be 'revisor:' or a test prefix/);
  assert.equal(connected, false);
});

test("connections turn the ready check off, do not queue commands while down and report status", async () => {
  const { EventEmitter } = await import("node:events");
  const { openKvsConnections } = await import("../src/kvs/kvs-connection.mjs");
  const made = [];
  class FakeRedis extends EventEmitter {
    constructor(url, options) {
      super();
      this.url = url;
      this.options = options;
      made.push(this);
    }
    async connect() { this.emit("ready"); }
    async quit() { this.quitted = true; }
  }
  const statuses = [];
  const connections = await openKvsConnections(new KvsTarget(URL_WITH_PASSWORD), {
    Redis: FakeRedis,
    onStatus: (role, value) => statuses.push(`${role}:${value}`),
  });
  assert.equal(made.length, 2);
  for (const connection of made) {
    assert.equal(connection.options.enableReadyCheck, false, "Garnet refuses INFO");
    assert.equal(connection.options.maxRetriesPerRequest, 1);
  }
  assert.equal(made[0].options.enableOfflineQueue, false);
  assert.equal(made[0].options.commandTimeout, 2_000);
  made[0].emit("error", new Error(`connect failed ${URL_WITH_PASSWORD}`));
  assert.deepEqual(statuses, ["client:ready", "subscriber:ready", "client:down"]);
  await connections.close();
  assert.ok(made.every((connection) => connection.quitted));
});
