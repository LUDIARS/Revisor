import assert from "node:assert/strict";
import { mkdirSync, mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { RevisorServerUnavailableError } from "../src/revisor-api-client.mjs";
import { runServiceVersionCommand } from "../src/service-version-command.mjs";
import { fakeRevisorApi } from "./helpers/fake-revisor-api.mjs";
import { removeFixture } from "./helpers/fixture-cleanup.mjs";

// catalog の置き場だけを持つ、空の作業場。
function workspace(t) {
  const root = mkdtempSync(join(tmpdir(), "revisor-version-command-"));
  mkdirSync(join(root, "Excubitor", "catalog"), { recursive: true });
  t.after(() => removeFixture(root));
  return root;
}

// 版の問い合わせは状態 DB を開かない。 登録と release state はサーバの API から受け取り、
// サーバが止まっていても残りを答える (spec/feature/db-access-boundary.md)。

test("reads the registrations from the server and answers without it when it is down", async (t) => {
  const cwd = workspace(t);
  const served = fakeRevisorApi({ "GET /v1/repositories": () => ({ repositories: [] }) });
  const writes = [];
  assert.equal(await runServiceVersionCommand(["version", "services", "no-such-service", "--json"], {
    cwd,
    stdout: { write: (value) => writes.push(value) },
    createApi: () => served,
  }), 0);
  assert.deepEqual(served.calls.map((call) => call.path), ["/v1/repositories"]);
  assert.equal(JSON.parse(writes[0]).note, undefined);

  const down = {
    get: async () => { throw new RevisorServerUnavailableError("http://127.0.0.1:1"); },
  };
  const offline = [];
  await runServiceVersionCommand(["version", "services", "no-such-service", "--json"], {
    cwd,
    stdout: { write: (value) => offline.push(value) },
    createApi: () => down,
  });
  assert.match(JSON.parse(offline[0]).note, /Revisor サーバに届かない/);
});

test("leaves other commands alone", async () => {
  assert.equal(await runServiceVersionCommand(["version", "show"], { createApi: () => { throw new Error("x"); } }), null);
});
