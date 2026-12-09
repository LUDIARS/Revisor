// 審査キューの「仕事が来た」合図 (spec/feature/kvs-signals.md の SPEC-KVS-SIGNALS-WAKE)。
//
// 投入した側 (サーバ) が `revisor:jobs:wake` に流し、キューを空にしているワーカーが受けて、
// 次の確認を待たずに取り出しに行く。 合図は速さのためだけで、取りこぼしてもワーカーは
// 索引付きの軽い確認 (`IDLE_QUEUE_CHECK_MS` ごと) で拾う。 正本は状態 DB の jobs。

/** 合図を受けているときの、キューの確認の間隔。 */
export const IDLE_QUEUE_CHECK_MS = 30_000;

/** 仕事が来たと流す。 KVS が無い・落ちているときは何もしない。 */
export async function announceJobQueued(kvs, { lane } = {}) {
  if (!kvs?.enabled) return false;
  const message = { origin: kvs.origin, ...(lane === "standard" || lane === "fast" ? { lane } : {}) };
  return kvs.call("jobs-wake:publish", (port) => port.publish("jobsWake", message), false).then((sent) => sent !== false);
}

/**
 * ワーカーが合図を待つ口。 `next()` は次の合図で解ける Promise (待つ側が何人でも 1 つ)。
 * `listening()` が false の間 (KVS が無い・購読が切れている) は合図が来ないので、
 * 呼ぶ側は短い間隔の確認に戻る。
 */
export async function listenForJobWake(kvs) {
  if (!kvs?.enabled) {
    return { listening: () => false, next: () => new Promise(() => {}), close: () => {} };
  }
  let wake = null;
  let pending = null;
  const fresh = () => {
    pending = new Promise((resolve) => { wake = resolve; });
  };
  fresh();
  const unsubscribe = await kvs.subscribe("jobsWake", () => {
    const resolve = wake;
    fresh();
    resolve();
  });
  return {
    listening: () => kvs.listening(),
    next: () => pending,
    close: () => unsubscribe(),
  };
}
