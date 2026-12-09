// トランザクションの中で使う口と、 「長いトランザクションを作らない」決まり。
//
// 書き込みのトランザクションは、 SQLite では DB ファイル全体の書き込みロックを、
// Postgres では行のロックとスナップショットを握る。 その間に審査・git・ネットワークを
// 待つと、 併走するワーカーや CLI が全員止まる。 決まりを呼ぶ側の注意に任せず、
// この口が時間を測って破る:
//   - 始めてから `maxDurationMs` を過ぎたら、 次の操作と終わりの確認で失敗させる
//   - DB の操作と操作の間が `maxIdleMs` を超えたら失敗させる (await で DB 以外を待った印)
//   - 終わったトランザクションの口を使ったら失敗させる
// 失敗したトランザクションは呼び出し側 (`db-port.mjs`) が rollback する。

/**
 * 既定の上限。 いまある一番重いトランザクションは、 一回きりの掃除の 1 バッチ
 * (`job-compaction.mjs` の 10 行。 1 行は最大数十 MB) で、 これが収まる値にしてある。
 * 操作の間の上限は、 1 行の JSON を解析・複製する時間 (数百 ms) に余裕を持たせた値。
 */
export const DEFAULT_TRANSACTION_LIMITS = Object.freeze({
  maxDurationMs: 30_000,
  maxIdleMs: 10_000,
});

/** 決まりを破ったトランザクション。 呼び出し側は rollback 済みの状態でこれを受け取る。 */
export class TransactionLimitError extends Error {
  constructor(message, { reason, elapsedMs }) {
    super(message);
    this.name = "TransactionLimitError";
    this.reason = reason;
    this.elapsedMs = elapsedMs;
  }
}

/** 終わったトランザクションの口を使った。 */
export class TransactionClosedError extends Error {
  constructor() {
    super("The database transaction has already ended; its handle cannot be used any more.");
    this.name = "TransactionClosedError";
  }
}

export function normalizeTransactionLimits(limits = {}) {
  const merged = { ...DEFAULT_TRANSACTION_LIMITS, ...limits };
  for (const [name, value] of Object.entries(merged)) {
    if (!Number.isFinite(value) || value <= 0) {
      throw new TypeError(`Transaction limit '${name}' must be a positive number.`);
    }
  }
  return Object.freeze(merged);
}

/**
 * トランザクション 1 つ分の口を作る。 `connection` は driver がトランザクションを
 * 始めた接続 (`query` / `exec` を持つ)。 返す `handle` を呼ぶ側へ渡し、
 * `finish()` で終わりの確認、 `end()` で口を閉じる。
 */
export function createTransactionHandle(connection, { limits, clock, mode, kind }) {
  const startedAt = clock();
  let lastActivityAt = startedAt;
  let ended = false;

  const check = () => {
    if (ended) throw new TransactionClosedError();
    const now = clock();
    const elapsedMs = now - startedAt;
    if (elapsedMs > limits.maxDurationMs) {
      throw new TransactionLimitError(
        `The database transaction ran for ${elapsedMs}ms, over the ${limits.maxDurationMs}ms limit.`
        + " Split the work into smaller transactions.",
        { reason: "duration", elapsedMs },
      );
    }
    const idleMs = now - lastActivityAt;
    if (idleMs > limits.maxIdleMs) {
      throw new TransactionLimitError(
        `The database transaction waited ${idleMs}ms between operations, over the ${limits.maxIdleMs}ms limit.`
        + " Do not wait for anything but the database inside a transaction.",
        { reason: "idle", elapsedMs },
      );
    }
  };

  const operate = async (operation, sql, params) => {
    check();
    try {
      return await connection[operation](sql, params);
    } finally {
      lastActivityAt = clock();
    }
  };

  const handle = Object.freeze({
    kind,
    mode,
    query: (sql, params = []) => operate("query", sql, params),
    exec: (sql, params = []) => operate("exec", sql, params),
  });

  return {
    handle,
    /** 呼ぶ側の処理が終わった直後に呼ぶ。 決まりを破っていたら投げる (commit しない)。 */
    finish: check,
    end() {
      ended = true;
    },
  };
}
