import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { PostgresTarget, SQLITE_TARGET } from "../../src/db-target.mjs";
import { migrationSetKey } from "../../src/postgres/migrations.mjs";
import { migrateRevisorSchema } from "../../src/postgres/migrator.mjs";
import { removeFixture } from "./fixture-cleanup.mjs";

// 状態 DB のテストを SQLite と Postgres の両方の実装で回すための道具。
//
// Postgres はテスト用のクラスタ (pg-test、CI では services の postgres) に、テストごとの
// 使い捨ての DB を `@ludiars/test-db` で作る。 DB は migration を当てたひな形
// (key は migration のハッシュ) から写すので、migration はひな形ごとに 1 回だけ当たる。
// `TEST_DATABASE_URL` が無ければ、skip せずに理由を書いて失敗する (道具の決まり)。

async function migrateTemplate(url) {
  const postgres = (await import("postgres")).default;
  const sql = postgres(url, { max: 1, onnotice: () => {} });
  try {
    await migrateRevisorSchema(sql);
  } finally {
    await sql.end({ timeout: 5 });
  }
}

let templateName = null;

/** migration を当てたひな形の DB の名前。 プロセスの中で 1 回だけ確かめる。 */
export async function revisorTemplate() {
  templateName ??= import("@ludiars/test-db")
    .then(({ ensureTemplate }) => ensureTemplate({ key: migrationSetKey(), migrate: migrateTemplate }))
    .catch((error) => {
      templateName = null;
      throw error;
    });
  return templateName;
}

async function createDatabase({ migrated }) {
  const { createTestDatabase } = await import("@ludiars/test-db");
  return createTestDatabase(migrated ? { template: await revisorTemplate() } : {});
}

/**
 * テスト 1 つ分の後始末。 `track` した口や store を先に閉じてから、DB と一時フォルダを消す
 * (node:test の after は登録した順に走るので、1 つの after にまとめる)。
 */
export function cleanupScope(t) {
  const closables = [];
  const disposers = [];
  t.after(async () => {
    for (const closable of closables.reverse()) await closable.close().catch(() => {});
    for (const dispose of disposers.reverse()) await dispose();
  });
  return {
    track(closable) {
      closables.push(closable);
      return closable;
    },
    onDispose(dispose) {
      disposers.push(dispose);
    },
  };
}

/** 使い捨ての Postgres の DB (`migrated` なら migration を当てたひな形から)。 */
export async function postgresDatabase(scope, { migrated = true } = {}) {
  const database = await createDatabase({ migrated });
  scope.onDispose(() => database.drop());
  return database;
}

/**
 * 実装ごとの道具。 `fresh(t)` はテスト 1 つ分の空の状態 DB を用意し、
 * `{ path, database, track }` (store に渡す置き場の基準、どの実装で開くか、閉じる物の登録) を返す。
 */
export function revisorDbBackend(kind) {
  if (kind !== "sqlite" && kind !== "postgres") throw new TypeError(`Unknown backend '${kind}'.`);
  return {
    kind,
    async fresh(t) {
      const scope = cleanupScope(t);
      const directory = mkdtempSync(join(tmpdir(), `revisor-${kind}-contract-`));
      scope.onDispose(() => removeFixture(directory));
      const path = join(directory, "revisor.db");
      const track = (closable) => scope.track(closable);
      if (kind === "sqlite") return { path, database: SQLITE_TARGET, track };
      const database = await postgresDatabase(scope);
      return { path, database: new PostgresTarget(database.url), track };
    },
  };
}
