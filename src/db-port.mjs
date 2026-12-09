import { AsyncLocalStorage } from "node:async_hooks";
import {
  createTransactionHandle,
  normalizeTransactionLimits,
} from "./db-transaction-handle.mjs";

// Revisor の状態 DB へ触る唯一の口。 呼ぶ側は SQL と値だけを渡し、 結果を await する。
//
//   query(sql, params)        → 行の配列
//   exec(sql, params)         → { changes }  (1 文。 DDL・更新・削除)
//   transaction(run, { mode }) → run(tx) の結果。 tx は query / exec を持つ
//   close()
//
// 中身 (driver) は差し替えられる。 node:sqlite (`sqlite-revisor-db.mjs`) と
// Postgres (`postgres/postgres-revisor-db.mjs`)。 口と tx は driver の `kind` を持つ。 driver の形:
//
//   kind                       "sqlite" など
//   singleConnection           true なら、 この口が呼び出しを 1 本ずつに並べる
//   query(sql, params)         行の配列 (同期でも Promise でもよい)
//   exec(sql, params)          { changes }
//   begin(mode)                トランザクションを始めた接続 { query, exec, commit, rollback }
//   close()
//
// 口が守らせること:
//   - 1 本の接続を共有する driver では、 トランザクションの途中に別の呼び出しの SQL が
//     割り込まない (割り込むと、 その SQL が他人のトランザクションの中で走る)
//   - 同じ順番待ち (`turns`) を渡された口どうしも 1 本ずつ通す。 SQLite は同じファイルを
//     開いた同じプロセスの別の接続が書き込みロックを待つと、 スレッドごと止まって
//     先のトランザクションが終われなくなるため (`sqlite-revisor-db.mjs`)
//   - トランザクションの中で、 外側の口 (db.query など) を使わせない。 tx を使うこと
//     (単一接続では待ち合わせで止まり、 複数接続ではトランザクションの外で走ってしまう)
//   - 長いトランザクションを作らない (`db-transaction-handle.mjs`)

/** 口の使い方の誤り。 SQL の失敗とは区別して投げる。 */
export class DbPortMisuseError extends Error {
  constructor(message) {
    super(message);
    this.name = "DbPortMisuseError";
  }
}

const TRANSACTION_MODES = new Set(["write", "rows", "read"]);

// いま開いているトランザクションの持ち主 (順番待ち、 無ければ口)。 口をまたいで見る。
const transactionScope = new AsyncLocalStorage();

/** 呼び出しを 1 本ずつ通す。 先の呼び出しが失敗しても後ろは止めない。 */
export class SerialTurns {
  #tail = Promise.resolve();

  run(operation) {
    const result = this.#tail.then(operation);
    this.#tail = result.then(() => undefined, () => undefined);
    return result;
  }
}

/**
 * driver を包んで口にする。
 *
 * @param driver 上の形の driver
 * @param options.limits トランザクションの上限 (`DEFAULT_TRANSACTION_LIMITS` を上書き)
 * @param options.clock 時刻 (ms)。 テストで差し替える
 * @param options.turns 別の口と共有する順番待ち (`SerialTurns`)。 無ければ単一接続の
 *   driver にだけ、 この口専用のものを作る
 */
export function createDbPort(driver, { limits = {}, clock = Date.now, turns: sharedTurns = null } = {}) {
  const transactionLimits = normalizeTransactionLimits(limits);
  const turns = sharedTurns ?? (driver.singleConnection ? new SerialTurns() : null);
  let closed = false;
  let port;
  // 同じ順番待ちを使う口のどれかでトランザクションが開いている間は、 そのどれも使わせない
  // (使うと、 順番待ちが自分自身を待って止まる)。
  const owner = () => turns ?? port;

  const takeTurn = (operation) => (turns ? turns.run(operation) : operation());

  const assertOutsideTransaction = (operation) => {
    if (closed) throw new DbPortMisuseError(`The Revisor database is closed; cannot ${operation}.`);
    if (transactionScope.getStore() === owner()) {
      throw new DbPortMisuseError(
        `Cannot ${operation} on the database while a transaction is open;`
        + " use the transaction handle passed to the callback.",
      );
    }
  };

  async function runTransaction(run, mode) {
    const connection = await driver.begin(mode);
    const transaction = createTransactionHandle(connection, {
      limits: transactionLimits, clock, mode, kind: driver.kind,
    });
    let result;
    try {
      result = await transactionScope.run(owner(), () => run(transaction.handle));
      transaction.finish();
    } catch (error) {
      transaction.end();
      try {
        await connection.rollback();
      } catch {
        // BEGIN 自体の失敗などで、 もう rollback 済み。 元のエラーを優先する。
      }
      throw error;
    }
    transaction.end();
    await connection.commit();
    return result;
  }

  port = Object.freeze({
    kind: driver.kind,

    async query(sql, params = []) {
      assertOutsideTransaction("query");
      return takeTurn(() => driver.query(sql, params));
    },

    async exec(sql, params = []) {
      assertOutsideTransaction("exec");
      return takeTurn(() => driver.exec(sql, params));
    },

    /**
     * `run(tx)` を 1 つのトランザクションで行う。 `mode: "write"` は書き込みのロックを
     * 先に取る (SQLite の BEGIN IMMEDIATE、Postgres は DB 全体の advisory lock)。
     * `mode: "rows"` も書き込みだが、Postgres では全体の lock を取らず、触る行を
     * `FOR UPDATE` (`db-row-lock.mjs`) で守る (審査キュー)。 SQLite では "write" と同じ。
     * `mode: "read"` は同じスナップショットで読む。
     * run が投げたら rollback して、 そのエラーを投げ直す。
     */
    async transaction(run, { mode = "write" } = {}) {
      if (typeof run !== "function") throw new TypeError("A transaction requires a callback.");
      if (!TRANSACTION_MODES.has(mode)) throw new TypeError(`Unknown transaction mode '${mode}'.`);
      assertOutsideTransaction("open a nested transaction");
      return takeTurn(() => runTransaction(run, mode));
    },

    async close() {
      if (closed) return;
      closed = true;
      await takeTurn(() => driver.close());
    },
  });
  return port;
}

/** 1 行だけ欲しいときの読み方。 無ければ null。 */
export async function queryOne(db, sql, params = []) {
  const rows = await db.query(sql, params);
  return rows[0] ?? null;
}
