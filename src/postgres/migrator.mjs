import { redactDbError } from "../db-error.mjs";
import { RevisorError } from "../errors.mjs";
import { revisorMigrations } from "./migrations.mjs";
import { EXPECTED_SCHEMA_FINGERPRINT, schemaFingerprint } from "./schema-fingerprint.mjs";

// migration の台帳 (`schema_migrations`) を見て、まだ当てていない版を当てる。
//
// - 複数のプロセス (サーバとワーカー) が同時に開いても 1 つだけが当てるよう、
//   advisory lock (この DB の中だけで効く) を取ってから台帳を読む。
// - 版ごとに 1 つのトランザクションで当て、台帳の行も同じトランザクションで書く。
// - 当て済みの版の checksum がコードと違う、またはコードの知らない版が当たっている
//   (新しい Revisor が当てた DB を古い Revisor が開いた) ときは、何も変えずに断る。
// - 当てた後のスキーマの指紋が期待と違えば断る (台帳の外で変えられたスキーマ)。

const MIGRATION_LOCK_SQL = "SELECT pg_advisory_lock(hashtext('revisor.schema-migrations'))";
const MIGRATION_UNLOCK_SQL = "SELECT pg_advisory_unlock(hashtext('revisor.schema-migrations'))";

const LEDGER_SQL = `CREATE TABLE IF NOT EXISTS schema_migrations (
  version integer PRIMARY KEY,
  name text NOT NULL,
  checksum text NOT NULL,
  applied_at timestamptz NOT NULL DEFAULT now()
)`;

/** スキーマが台帳・指紋と合わない。 */
export class RevisorSchemaError extends RevisorError {
  constructor(message) {
    super(message);
    this.name = "RevisorSchemaError";
  }
}

async function appliedVersions(connection) {
  const rows = await connection.unsafe("SELECT version, name, checksum FROM schema_migrations ORDER BY version");
  return Array.from(rows);
}

/** 当て済みの版がコードと一致するかを確かめ、まだ当てていない版を返す。 */
function pendingMigrations(applied) {
  const migrations = revisorMigrations();
  const known = new Map(migrations.map((migration) => [migration.version, migration]));
  for (const row of applied) {
    const migration = known.get(row.version);
    if (!migration) {
      throw new RevisorSchemaError(
        `The Revisor database has migration ${row.version}, which this Revisor does not know. Update Revisor.`,
      );
    }
    if (migration.checksum !== row.checksum) {
      throw new RevisorSchemaError(
        `Migration ${row.version} (${migration.name}) was changed after it was applied; applied migrations are frozen.`,
      );
    }
  }
  const done = new Set(applied.map((row) => row.version));
  return migrations.filter((migration) => !done.has(migration.version));
}

async function applyMigration(connection, migration) {
  await connection.unsafe("BEGIN");
  try {
    // 本文は複数の文を持つので、単純問い合わせのプロトコルで送る。
    await connection.unsafe(migration.sql).simple();
    await connection.unsafe(
      "INSERT INTO schema_migrations (version, name, checksum) VALUES ($1, $2, $3)",
      [migration.version, migration.name, migration.checksum],
    );
    await connection.unsafe("COMMIT");
  } catch (error) {
    await connection.unsafe("ROLLBACK").catch(() => {
      // 接続ごと壊れているときは rollback も失敗する。 元のエラーを優先する。
    });
    throw error;
  }
}

async function verifyFingerprint(connection) {
  const actual = await schemaFingerprint((sql) => connection.unsafe(sql));
  if (actual !== EXPECTED_SCHEMA_FINGERPRINT) {
    throw new RevisorSchemaError(
      `The Revisor database schema does not match its migrations (fingerprint ${actual}, expected ${EXPECTED_SCHEMA_FINGERPRINT}).`
      + " Do not change the schema outside the migration ledger.",
    );
  }
}

async function withReservedConnection(sql, run) {
  const connection = await sql.reserve();
  try {
    return await run(connection);
  } finally {
    connection.release();
  }
}

function rethrow(error) {
  if (error instanceof RevisorError) throw error;
  throw redactDbError(error);
}

/**
 * まだ当てていない migration を当て、指紋を確かめる。 `sql` は postgres.js の接続の束。
 * @returns 当てた版の番号
 */
export async function migrateRevisorSchema(sql) {
  try {
    return await withReservedConnection(sql, async (connection) => {
      await connection.unsafe(MIGRATION_LOCK_SQL);
      try {
        await connection.unsafe(LEDGER_SQL);
        const pending = pendingMigrations(await appliedVersions(connection));
        for (const migration of pending) await applyMigration(connection, migration);
        await verifyFingerprint(connection);
        return pending.map((migration) => migration.version);
      } finally {
        await connection.unsafe(MIGRATION_UNLOCK_SQL).catch(() => {
          // 接続が壊れていれば lock はセッションと一緒に外れる。
        });
      }
    });
  } catch (error) {
    return rethrow(error);
  }
}

/**
 * 読むだけの口のための確認。 何も当てず、台帳が最新で指紋が合うことだけを確かめる。
 */
export async function verifyRevisorSchema(sql) {
  try {
    await withReservedConnection(sql, async (connection) => {
      const [ledger] = Array.from(await connection.unsafe("SELECT to_regclass('schema_migrations') IS NOT NULL AS present"));
      const pending = ledger?.present ? pendingMigrations(await appliedVersions(connection)) : revisorMigrations();
      if (pending.length > 0) {
        throw new RevisorSchemaError("The Revisor database has migrations that are not applied yet; open it for writing first.");
      }
      await verifyFingerprint(connection);
    });
  } catch (error) {
    rethrow(error);
  }
}
