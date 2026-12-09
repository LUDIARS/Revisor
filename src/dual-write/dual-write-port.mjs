import { setCounterNext, takeCounter } from "../revisor-db.mjs";
import { driftReason, recordDualWriteDrift } from "./dual-write-drift.mjs";

// 二重書きの口 (spec/feature/state-db-dual-write.md)。 `db-port.mjs` と同じ形の口を、正本 (primary) と
// 影 (shadow) の 2 つの口の上に作る。 呼ぶ側 (store・保存期間の掃除) は今までどおり 1 つの口として使う。
//
//   query                 正本だけを読む
//   exec                  1 文の書き込みのトランザクション ("rows") として、下の transaction を通る
//   transaction("read")   正本だけで読む
//   transaction("write" / "rows")
//                         正本のトランザクションで run(tx) を走らせ、tx.exec の文と採番を順に覚える。
//                         run が終わったら、正本を commit する前に、覚えた文を影の 1 つのトランザクション
//                         (同じ mode) で同じ順に流す。 正本の書き込みの lock を持ったまま写すので、
//                         プロセスをまたいでも影に当たる順番は正本と同じになる。
//
// 影で失敗したとき (SPEC-STATE-DB-DUAL-WRITE-FAILURE):
//   - 正本を優先する。 影の失敗では正本を rollback しない。
//   - 影のトランザクションは rollback し、正本の meta に「写せなかった 1 件」を同じトランザクションで足す
//     (`dual-write-drift.mjs`)。 ずれた行は毎晩の比較が主キーで拾う。
//   - 影を待つのは `budgetMs` まで。 超えたら影のトランザクションを見捨て (commit させない)、失敗として扱う。
//   - 失敗の後 `cooldownMs` の間は影へ写さず、写さなかった書き込みを同じく記録する
//     (影が落ちている間、書き込みのたびに待たない)。 その後の書き込みで影を開き直す。
//
// 採番は正本が持つ: tx.takeCounter (`revisor-db.mjs` の takeCounter が使う) が正本で番号を取り、影へは
// 「次に渡す番号」を置く (SQLite は meta、Postgres は setval(…, false))。
//
// 写さないもの: 読む文 (query。 SELECT … FOR UPDATE・advisory lock・nextval を含む) と、正本だけの
// 一回きりの移行 (`unmirrored` の口で当てる。 SQLite の形の整えは影に要らない)。

export const DEFAULT_SHADOW_BUDGET_MS = 5_000;
export const DEFAULT_SHADOW_COOLDOWN_MS = 30_000;

const WRITE_MODES = new Set(["write", "rows"]);

class ShadowAbandoned extends Error {
  constructor() {
    super("The shadow transaction was abandoned.");
    this.name = "ShadowAbandoned";
    this.dualWriteReason = "shadow_timeout";
  }
}

function defaultLog(line) {
  process.stderr.write(`${line}\n`);
}

/**
 * @param primary 正本の口 (`openRevisorDb` が返すもの)
 * @param openShadow 影の口を開く関数。 開けなければ投げる (失敗として扱い、cooldown の後に開き直す)
 * @param options.budgetMs 影の書き込みを待つ上限
 * @param options.cooldownMs 影の失敗の後、写さずに記録だけする時間
 * @param options.clock 時刻 (ms)
 * @param options.log 1 行のログ (理由の code だけを出す)
 */
export function createDualWritePort(primary, openShadow, {
  budgetMs = DEFAULT_SHADOW_BUDGET_MS,
  cooldownMs = DEFAULT_SHADOW_COOLDOWN_MS,
  clock = Date.now,
  log = defaultLog,
} = {}) {
  let shadow = null;
  let opening = null;
  let suspendedUntil = 0;
  let closed = false;

  async function shadowPort() {
    if (shadow) return shadow;
    opening ??= Promise.resolve().then(openShadow).finally(() => {
      opening = null;
    });
    const opened = await opening;
    if (closed) {
      await opened.close().catch(() => {});
      throw new Error("The dual-write port is closed.");
    }
    shadow ??= opened;
    if (shadow !== opened) await opened.close().catch(() => {});
    return shadow;
  }

  async function replay(stx, operations, isAbandoned) {
    for (const operation of operations) {
      if (isAbandoned()) throw new ShadowAbandoned();
      if (operation.counter) await setCounterNext(stx, operation.counter, operation.next);
      else await stx.exec(operation.sql, operation.params);
    }
    if (isAbandoned()) throw new ShadowAbandoned();
  }

  async function writeShadow(operations, mode) {
    let abandoned = false;
    let timer = null;
    const work = (async () => {
      const port = await shadowPort();
      await port.transaction((stx) => replay(stx, operations, () => abandoned), { mode });
    })();
    const timeout = new Promise((_, reject) => {
      timer = setTimeout(() => {
        abandoned = true;
        reject(new ShadowAbandoned());
      }, budgetMs);
      timer.unref?.();
    });
    try {
      await Promise.race([work, timeout]);
    } finally {
      clearTimeout(timer);
      // 見捨てた後に終わった影の失敗は、もう誰も待っていない。
      work.catch(() => {});
    }
  }

  async function recordDrift(ptx, reason) {
    try {
      await recordDualWriteDrift(ptx, { reason, at: new Date(clock()).toISOString() });
    } catch (error) {
      // 記録に失敗しても正本の書き込みは捨てない。 比較が主キーで拾う。
      log(`Revisor dual write: could not record the drift (${driftReason(error)}).`);
    }
  }

  async function mirror(ptx, operations, mode) {
    if (operations.length === 0) return;
    if (clock() < suspendedUntil) {
      await recordDrift(ptx, "shadow_suspended");
      return;
    }
    try {
      await writeShadow(operations, mode);
    } catch (error) {
      const reason = driftReason(error);
      suspendedUntil = clock() + cooldownMs;
      log(`Revisor dual write: the ${shadow?.kind ?? "shadow"} database missed a write (${reason});`
        + ` writes are recorded without copying for ${cooldownMs}ms.`);
      if (shadow && reason !== "shadow_timeout") {
        // 開き直せば直る失敗 (接続の切れ) に備えて、次の書き込みで開き直す。
        const stale = shadow;
        shadow = null;
        stale.close().catch(() => {});
      }
      await recordDrift(ptx, reason);
    }
  }

  function mirroredHandle(ptx, operations) {
    return Object.freeze({
      kind: ptx.kind,
      mode: ptx.mode,
      dualWrite: true,
      query: (sql, params = []) => ptx.query(sql, params),
      async exec(sql, params = []) {
        const result = await ptx.exec(sql, params);
        operations.push({ sql, params: [...params] });
        return result;
      },
      async takeCounter(key) {
        const value = await takeCounter(ptx, key);
        operations.push({ counter: key, next: value + 1 });
        return value;
      },
    });
  }

  const port = Object.freeze({
    kind: primary.kind,
    /** 正本の口。 写さない一回きりの移行 (SQLite の形の整え) だけに使う。 */
    unmirrored: primary,
    dualWrite: Object.freeze({ primary: primary.kind }),

    query(sql, params = []) {
      return primary.query(sql, params);
    },

    exec(sql, params = []) {
      return port.transaction((tx) => tx.exec(sql, params), { mode: "rows" });
    },

    async transaction(run, { mode = "write" } = {}) {
      if (typeof run !== "function") throw new TypeError("A transaction requires a callback.");
      if (!WRITE_MODES.has(mode)) return primary.transaction(run, { mode });
      return primary.transaction(async (ptx) => {
        const operations = [];
        const result = await run(mirroredHandle(ptx, operations));
        await mirror(ptx, operations, mode);
        return result;
      }, { mode });
    },

    async close() {
      if (closed) return;
      closed = true;
      const pending = opening;
      await primary.close();
      const opened = shadow ?? await pending?.catch(() => null);
      shadow = null;
      await opened?.close();
    },
  });
  return port;
}
