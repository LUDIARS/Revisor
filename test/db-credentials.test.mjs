import assert from "node:assert/strict";
import test from "node:test";
import { withoutDbAccess, workerSpawnEnvironment } from "../src/db-access-boundary.mjs";
import {
  adoptDbCredentials,
  dbCredential,
  forgetDbCredentials,
  testDatabaseEnvironment,
  withoutDbCredentials,
} from "../src/db-credentials.mjs";
import { registeredTestEnvironment } from "../src/test-environment.mjs";

const PRODUCTION = "postgres://revisor_app:prod@127.0.0.1:5433/revisor";
const TEST_DB = "postgres://ludiars_test:test@127.0.0.1:5434/postgres";
const TEST_KVS = "redis://ludiars_test:test@127.0.0.1:6382";

test("the entry adopts the URLs out of the env, whatever their case", (t) => {
  t.after(forgetDbCredentials);
  const env = { PATH: "x", revisor_database_url: PRODUCTION, TEST_DATABASE_URL: TEST_DB, TEST_KVS_URL: TEST_KVS, REVISOR_KVS_URL: "" };
  adoptDbCredentials(env);
  assert.deepEqual(env, { PATH: "x" });
  assert.equal(dbCredential("REVISOR_DATABASE_URL", {}), PRODUCTION);
  assert.equal(dbCredential("REVISOR_KVS_URL", {}), null, "an empty value is not kept");
});

test("workers get the adopted URLs back; nothing else does", (t) => {
  t.after(forgetDbCredentials);
  adoptDbCredentials({ REVISOR_DATABASE_URL: PRODUCTION, TEST_DATABASE_URL: TEST_DB });
  assert.deepEqual(workerSpawnEnvironment({ PATH: "x" }), {
    PATH: "x", REVISOR_DATABASE_URL: PRODUCTION, TEST_DATABASE_URL: TEST_DB, REVISOR_DB_ROLE: "worker",
  });
  assert.deepEqual(registeredTestEnvironment({ PATH: "x" }), { PATH: "x" });
  assert.deepEqual(testDatabaseEnvironment({}), { TEST_DATABASE_URL: TEST_DB });
});

test("registered tests never see a connection URL or the DB role", () => {
  const env = {
    PATH: "x",
    REVISOR_DB_ROLE: "worker",
    REVISOR_DATABASE_URL: PRODUCTION,
    Revisor_Kvs_Url: "redis://x",
    Revisor_Kvs: "on",
    TEST_DATABASE_URL: TEST_DB,
    TEST_KVS_URL: TEST_KVS,
    CONCORDIA_DATABASE_URL: "postgres://other",
    DATABASE_URL: "postgres://generic",
    PGPASSWORD: "pw",
    DATABASE_NAME: "kept",
  };
  assert.deepEqual(registeredTestEnvironment(env), { PATH: "x", DATABASE_NAME: "kept" });
  assert.deepEqual(withoutDbAccess(env), { PATH: "x", DATABASE_NAME: "kept" });
  assert.deepEqual(Object.keys(withoutDbCredentials(env)).sort(), ["DATABASE_NAME", "PATH", "REVISOR_DB_ROLE", "Revisor_Kvs"]);
});

test("the test URLs come from the env first, then from what the entry adopted", (t) => {
  t.after(forgetDbCredentials);
  assert.deepEqual(testDatabaseEnvironment({ TEST_DATABASE_URL: TEST_DB }), { TEST_DATABASE_URL: TEST_DB });
  adoptDbCredentials({ TEST_KVS_URL: TEST_KVS });
  assert.deepEqual(testDatabaseEnvironment({ TEST_DATABASE_URL: TEST_DB }), { TEST_DATABASE_URL: TEST_DB, TEST_KVS_URL: TEST_KVS });
  assert.deepEqual(testDatabaseEnvironment({ REVISOR_DATABASE_URL: PRODUCTION }), { TEST_KVS_URL: TEST_KVS },
    "the production URL is never a test URL");
});
