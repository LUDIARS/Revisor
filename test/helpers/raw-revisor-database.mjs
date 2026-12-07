import { DatabaseSync } from "node:sqlite";
import { openRevisorDb } from "../../src/revisor-db.mjs";

/**
 * テストの下ごしらえ用。 Revisor の口でスキーマを作ってから、 生の SQLite 接続を返す
 * (古い形の行を直接書き込む・中身を直接確かめるため)。 呼んだ側が close する。
 */
export async function openRawRevisorDatabase(path) {
  const db = await openRevisorDb(path);
  await db.close();
  return new DatabaseSync(path);
}

/**
 * 生の SQLite 接続を口 (`db-port.mjs`) と同じ形で使う。 同じ接続の未確定の状態を
 * 口越しの関数で読むテスト用。 上限や割り込みの検査はしない。
 */
export function rawPort(database) {
  const port = {
    query: async (sql, params = []) => database.prepare(sql).all(...params),
    exec: async (sql, params = []) => {
      const { changes } = database.prepare(sql).run(...params);
      return { changes: Number(changes) };
    },
    transaction: async (run, { mode = "write" } = {}) => {
      database.exec(mode === "write" ? "BEGIN IMMEDIATE" : "BEGIN");
      try {
        const result = await run(port);
        database.exec("COMMIT");
        return result;
      } catch (error) {
        database.exec("ROLLBACK");
        throw error;
      }
    },
  };
  return port;
}
