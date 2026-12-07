// @implements spec/feature/approved-push-handoff.md — durable single-attempt ledger
import { queryOne } from "./db-port.mjs";
import { openRevisorDb } from "./revisor-db.mjs";

const TABLE_SCHEMA = `CREATE TABLE IF NOT EXISTS push_handoffs (
  id TEXT PRIMARY KEY, digest TEXT NOT NULL, document TEXT NOT NULL,
  session_id TEXT NOT NULL, status TEXT NOT NULL, detail TEXT NOT NULL,
  updated_at TEXT NOT NULL)`;

export class PushHandoffStore {
  #db;

  /** 開いて表を整える。 失敗したら開いた口を閉じてから投げる。 */
  static async open(path) {
    const db = await openRevisorDb(path);
    try {
      await db.exec(TABLE_SCHEMA);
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
    const result = await this.#db.exec(`INSERT OR IGNORE INTO push_handoffs
      (id,digest,document,session_id,status,detail,updated_at) VALUES(?,?,?,?,'awaiting_approval','{}',?)`,
    [handoff.id, digest, JSON.stringify(handoff), sessionId, now]);
    return result.changes === 1;
  }

  async transition(id, from, to, detail, now) {
    const result = await this.#db.exec(
      "UPDATE push_handoffs SET status=?,detail=?,updated_at=? WHERE id=? AND status=?",
      [to, JSON.stringify(detail), now, id, from],
    );
    if (result.changes !== 1) throw new Error("Handoff ownership changed; refusing publication");
  }
}
