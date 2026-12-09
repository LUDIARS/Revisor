import { createDbPort } from "../db-port.mjs";
import { redactDbError } from "../db-error.mjs";
import { migrateRevisorSchema, verifyRevisorSchema } from "./migrator.mjs";
import { acquirePostgresPool } from "./postgres-connection.mjs";
import { toPostgresPlaceholders } from "./sql-placeholders.mjs";

// Revisor の状態 DB の Postgres 版の driver。 口 (`db-port.mjs`) の向こう側にあり、
// 呼ぶ側はこのファイルを直接使わない (`revisor-db.mjs` の `openRevisorDb` を使う)。
//
// - SQL は SQLite と同じ `?` の位置パラメータで受け、`$n` に置き換えて送る。
// - 書き込みのトランザクション ("write") は、この DB の中で 1 つだけの advisory lock
//   (`pg_advisory_xact_lock`) を取ってから進める。 SQLite の BEGIN IMMEDIATE と同じく、
//   書き込みは 1 本ずつ通り、読んでから書く処理 (採番・PR の更新) が割り込まれない。
// - 審査キューの書き込み ("rows") は全体の lock を取らない。 触る行を `FOR UPDATE`、
//   取り出しと掃除は `FOR UPDATE SKIP LOCKED` で取り (`db-row-lock.mjs`)、PR の書き込みとも
//   互いとも待ち合わせない (R-6)。
// - 読むトランザクションは REPEATABLE READ READ ONLY (1 つのスナップショットで読む)。
// - driver のエラーはすべて `redactDbError` を通す (DETAIL・パラメータ・SQL を落とす)。

const BEGIN_WRITE = "BEGIN ISOLATION LEVEL READ COMMITTED";
const BEGIN_READ = "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY";
const WRITE_LOCK = "SELECT pg_advisory_xact_lock(hashtext('revisor.state-write'))";

async function guarded(operation) {
  try {
    return await operation();
  } catch (error) {
    throw redactDbError(error);
  }
}

function statementOn(target) {
  return {
    query: (sql, params) => guarded(async () => Array.from(await target.unsafe(toPostgresPlaceholders(sql), params))),
    exec: (sql, params) => guarded(async () => ({ changes: (await target.unsafe(toPostgresPlaceholders(sql), params)).count ?? 0 })),
  };
}

async function beginOn(sql, mode) {
  const connection = await guarded(() => sql.reserve());
  try {
    await connection.unsafe(mode === "read" ? BEGIN_READ : BEGIN_WRITE);
    if (mode === "write") await connection.unsafe(WRITE_LOCK);
  } catch (error) {
    await connection.unsafe("ROLLBACK").catch(() => {
      // BEGIN 自体が失敗したときは rollback する相手が無い。 元のエラーを優先する。
    });
    connection.release();
    throw redactDbError(error);
  }
  const finish = (statement) => guarded(async () => {
    try {
      await connection.unsafe(statement);
    } finally {
      connection.release();
    }
  });
  return {
    ...statementOn(connection),
    commit: () => finish("COMMIT"),
    rollback: () => finish("ROLLBACK"),
  };
}

function createPostgresDriver(pool) {
  return {
    kind: "postgres",
    // 接続の束から借りるので、口が呼び出しを 1 本ずつに並べる必要は無い。
    singleConnection: false,
    ...statementOn(pool.sql),
    begin: (mode) => beginOn(pool.sql, mode),
    close: () => guarded(() => pool.release()),
  };
}

// プロセスの中で、URL ごとに migration (読むだけの口は確認) を 1 回だけ行う。
// 失敗したら次に開くときにやり直す。
const preparedSchemas = new Map();

function prepareSchemaOnce(url, sql, readOnly) {
  const key = `${readOnly ? "verify" : "migrate"}\n${url}`;
  let prepared = preparedSchemas.get(key);
  if (!prepared) {
    prepared = (readOnly ? verifyRevisorSchema(sql) : migrateRevisorSchema(sql))
      .catch((error) => {
        preparedSchemas.delete(key);
        throw error;
      });
    preparedSchemas.set(key, prepared);
  }
  return prepared;
}

/**
 * Postgres の状態 DB を開いて口を返す。 書ける口は台帳の migration を当ててから返す。
 * `readOnly` は何も当てず、台帳と指紋が合うことだけを確かめて、読むだけの接続で開く。
 */
export async function openPostgresRevisorDb(url, { readOnly = false, limits, clock } = {}) {
  const pool = await acquirePostgresPool(url, { readOnly });
  try {
    await prepareSchemaOnce(url, pool.sql, readOnly);
  } catch (error) {
    await pool.release().catch(() => {
      // 開けなかった口の後始末。 元の失敗を優先する。
    });
    throw error;
  }
  return createDbPort(createPostgresDriver(pool), { limits, clock });
}
