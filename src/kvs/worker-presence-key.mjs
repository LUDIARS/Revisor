import { randomBytes } from "node:crypto";

// ワーカーの presence を KVS に出す (spec/feature/kvs-signals.md の SPEC-KVS-SIGNALS-PRESENCE)。
//
// `SET revisor:worker:presence <印> NX PX 30000` で置き、10 秒ごとに延ばす。 落ちたワーカーの印は
// 30 秒で消える。 これは「動いているワーカーが居る」ことの速い目印で、排他ではない:
//   - 同じ job を二度走らせないのは状態 DB の取り出し (Postgres では `SKIP LOCKED`)。
//   - ワーカーを起こすかどうかは、今までどおりこの PC のファイルの lock (`worker-spawn.mjs`) で決める。
//     落ちたワーカーの印は最長 30 秒残るので、それを見て起こさないと、その間の投入が誰にも拾われない。
// サーバは、段階プールの稼働 (`review-pool-status.mjs`) を読むときに、この印で生きているかを確かめる。

export const PRESENCE_TTL_MS = 30_000;
export const PRESENCE_RENEW_MS = 10_000;

/**
 * 印を置いて延ばし続ける。 返す `release` で止めて、自分の印なら消す。
 * 先に別の印があっても (落ちたワーカーの残り・別の PC のワーカー) 動き続け、印が消えたら置き直す。
 */
export async function holdWorkerPresence(kvs, {
  token = randomBytes(16).toString("hex"),
  setInterval: every = setInterval,
  clearInterval: stop = clearInterval,
} = {}) {
  if (!kvs?.enabled) return { token: null, release: async () => {} };
  const place = () => kvs.call(
    "worker-presence:set",
    (port) => port.setString("workerPresence", null, token, { ttlMs: PRESENCE_TTL_MS, onlyIfAbsent: true }),
    false,
  );
  const renew = async () => {
    const current = await kvs.call("worker-presence:get", (port) => port.getString("workerPresence", null), null);
    if (current === token) {
      await kvs.call("worker-presence:extend", (port) => port.extend("workerPresence", null, { ttlMs: PRESENCE_TTL_MS }), false);
    } else if (current === null) {
      await place();
    }
  };
  await place();
  const timer = every(() => {
    renew().catch(() => {
      // call は投げないが、念のため時計を止めない。
    });
  }, PRESENCE_RENEW_MS);
  timer?.unref?.();
  let released = false;
  return {
    token,
    async release() {
      if (released) return;
      released = true;
      stop(timer);
      // 読んでから消すまでの間に別の印に替わることは、30 秒の TTL の中ではまず無い。 替わっていても
      // 消えるのは「速い目印」だけで、次の延長で置き直される。
      const current = await kvs.call("worker-presence:get", (port) => port.getString("workerPresence", null), null);
      if (current === token) await kvs.call("worker-presence:remove", (port) => port.remove("workerPresence", null), false);
    },
  };
}

/** 生きているワーカーの印があるか。 分からない (KVS が無い・落ちている) ときは null。 */
export async function workerPresenceSeen(kvs) {
  if (!kvs?.enabled) return null;
  const marker = Symbol("unknown");
  const value = await kvs.call("worker-presence:get", (port) => port.getString("workerPresence", null), marker);
  if (value === marker) return null;
  return value !== null;
}
