// @implements spec/feature/approved-push-handoff.md — durable single-attempt ledger
import { queryOne } from "./db-port.mjs";
import { resolveDbTarget } from "./db-target.mjs";
import { isSqliteDb, openRevisorDb, unmirrored } from "./revisor-db.mjs";

const TABLE_SCHEMA = `CREATE TABLE IF NOT EXISTS push_handoffs (
  id TEXT PRIMARY KEY, digest TEXT NOT NULL, document TEXT NOT NULL,
  session_id TEXT NOT NULL, status TEXT NOT NULL, detail TEXT NOT NULL,
  updated_at TEXT NOT NULL)`;

/**
 * SQLite の台帳の表を整える (Postgres の表は台帳の基準のスキーマにある)。 二重書きでは正本が
 * SQLite のときだけ、写さずに当てる。
 */
export async function ensurePushHandoffTable(db) {
  if (isSqliteDb(db)) await unmirrored(db).exec(TABLE_SCHEMA);
}

/** 台帳の状態が、呼ぶ側の思っていた状態 (from) から既に動いていた。 */
export class HandoffTransitionConflictError extends Error {
  constructor() {
    super("Handoff ownership changed; refusing publication");
    this.name = "HandoffTransitionConflictError";
  }
}

export class PushHandoffStore {
  #db;

  /**
   * 開いて表を整える (SQLite だけ。 Postgres の表は台帳の基準のスキーマにある)。
   * 失敗したら開いた口を閉じてから投げる。
   */
  static async open(path, { database = resolveDbTarget() } = {}) {
    const db = await openRevisorDb(path, { database });
    try {
      await ensurePushHandoffTable(db);
    } catch (error) {
      await db.close();
      throw error;
    }
    return new PushHandoffStore(db);
  }

  constructor(db) {
    this.#db = db;
  }

  close() {
    return this.#db.close();
  }

  async find(id) {
    const row = await queryOne(this.#db, "SELECT * FROM push_handoffs WHERE id=?", [id]);
    return row ? { ...row, document: JSON.parse(row.document), detail: JSON.parse(row.detail) } : null;
  }

  async create(handoff, sessionId, digest, now) {
    const result = await this.#db.exec(`INSERT INTO push_handoffs
      (id,digest,document,session_id,status,detail,updated_at) VALUES(?,?,?,?,'awaiting_approval','{}',?)
      ON CONFLICT(id) DO NOTHING`,
    [handoff.id, digest, JSON.stringify(handoff), sessionId, now]);
    return result.changes === 1;
  }

  async transition(id, from, to, detail, now) {
    const result = await this.#db.exec(
      "UPDATE push_handoffs SET status=?,detail=?,updated_at=? WHERE id=? AND status=?",
      [to, JSON.stringify(detail), now, id, from],
    );
    if (result.changes !== 1) throw new HandoffTransitionConflictError();
  }
}
