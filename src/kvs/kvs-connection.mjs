// KVS (Garnet) への接続。 driver (ioredis) は KVS を使うときだけ読み込む。
//
// - Garnet は `revisor` ユーザーにも INFO を断るので、ready check を切る。
// - KVS は速さと通知だけに使う。 落ちているときにコマンドを溜めて待たせない
//   (offline queue を切り、1 回の再送で諦める)。 失敗は呼ぶ側 (`revisor-kvs.mjs`) が受けて、
//   正本 (状態 DB) だけで動き続ける。
// - 接続し直すときの間隔は最大 5 秒。
// - 誤りの文に URL (パスワード) を出さない。

const COMMAND_TIMEOUT_MS = 2_000;
const CONNECT_TIMEOUT_MS = 5_000;
const MAX_RECONNECT_DELAY_MS = 5_000;

async function loadDriver(Redis) {
  if (Redis) return Redis;
  return (await import("ioredis")).default;
}

function clientOptions({ subscriber }) {
  return {
    enableReadyCheck: false,
    lazyConnect: true,
    connectTimeout: CONNECT_TIMEOUT_MS,
    maxRetriesPerRequest: 1,
    // 購読の接続は、つながる前に出した SUBSCRIBE を溜めて、つながったら送る。
    enableOfflineQueue: subscriber,
    ...(subscriber ? {} : { commandTimeout: COMMAND_TIMEOUT_MS }),
    autoResubscribe: true,
    retryStrategy: (times) => Math.min(times * 500, MAX_RECONNECT_DELAY_MS),
  };
}

/**
 * コマンド用と購読用の 2 本の接続を作る (購読中の接続はほかのコマンドを送れない)。
 * つながるのを待たずに返す。 つながらない間のコマンドはすぐ失敗する。
 *
 * @param target `kvs-target.mjs` の KvsTarget
 * @param options.Redis ioredis の既定の export (テストで差し替える)
 * @param options.onStatus 接続の状態が変わったとき ("ready" | "down")
 */
export async function openKvsConnections(target, { Redis, onStatus = () => {} } = {}) {
  const Driver = await loadDriver(Redis);
  const url = target.connectionUrl();
  const client = new Driver(url, clientOptions({ subscriber: false }));
  const subscriber = new Driver(url, clientOptions({ subscriber: true }));
  for (const [role, connection] of [["client", client], ["subscriber", subscriber]]) {
    // 'error' を受ける相手が居ないと ioredis は stderr に書く。 誤りの文は URL を含みうるので
    // 中身は捨て、状態だけを伝える。
    connection.on("error", () => onStatus(role, "down"));
    connection.on("close", () => onStatus(role, "down"));
    connection.on("ready", () => onStatus(role, "ready"));
    connection.connect().catch(() => onStatus(role, "down"));
  }
  return {
    client,
    subscriber,
    async close() {
      for (const connection of [subscriber, client]) {
        try {
          await connection.quit();
        } catch {
          connection.disconnect();
        }
      }
    },
  };
}
