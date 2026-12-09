import { randomBytes } from "node:crypto";
import { serviceLog } from "../service-log.mjs";
import { openKvsConnections } from "./kvs-connection.mjs";
import { checkKeyPrefix, createKvsPort, PRODUCTION_KEY_PREFIX } from "./kvs-port.mjs";
import { KvsSchemaError } from "./kvs-schema.mjs";
import { resolveKvsTarget } from "./kvs-target.mjs";

// アプリから見た KVS (spec/feature/kvs-signals.md の SPEC-KVS-SIGNALS-FAILURE)。
//
// KVS は速さと通知のためだけにある。 正しさ (キューの取り出し・PR の記録・排他) は状態 DB が持つ。
// だから KVS の失敗は呼ぶ側へ投げない:
//   - 接続が無い・落ちた・コマンドが失敗した → 既定の値 (null / false) を返し、状態の変わり目だけを
//     記録する。 呼ぶ側は KVS が無いときの動き (ファイルの lock・短い間隔の確認・プロセスの中の通知)
//     に戻る。
//   - 許可リストに合わない書き込み (KvsSchemaError) はコードの誤り。 KVS には送らず、error で記録する。
//
// KVS を使わない設定 (既定) では `NO_KVS` を返す。 どの操作も何もしない。

const DISABLED_FALLBACK = Object.freeze({
  enabled: false,
  origin: null,
  available: () => false,
  listening: () => false,
  call: async (_label, _operation, fallback = null) => fallback,
  subscribe: async () => () => {},
  onListening: () => () => {},
  close: async () => {},
});

/** KVS を使わないときの口。 */
export const NO_KVS = DISABLED_FALLBACK;

/** プロセスごとの印。 自分が出した通知を自分で受け直さないために、通知に付ける。 */
export function processOrigin() {
  return randomBytes(8).toString("hex");
}

/**
 * 口 (`kvs-port.mjs`) を包んで、失敗を投げない KVS にする。
 *
 * @param options.port      口
 * @param options.close     接続を閉じる
 * @param options.log       serviceLog の形
 * @param options.origin    このプロセスの印
 */
export function createRevisorKvs({ port, close = async () => {}, log = serviceLog, origin = processOrigin() }) {
  const status = { client: "connecting", subscriber: "connecting" };
  const listeningWatchers = new Set();
  let reportedDown = false;

  const markDown = (label) => {
    if (reportedDown) return;
    reportedDown = true;
    log("kvs_unavailable", { operation: label }, { level: "warn" });
  };
  const markUp = () => {
    if (!reportedDown) return;
    reportedDown = false;
    log("kvs_restored", {});
  };

  const kvs = {
    enabled: true,
    origin,
    prefix: port.prefix,

    /** コマンドを送れる状態か。 */
    available: () => status.client === "ready",

    /** 購読が生きているか。 */
    listening: () => status.subscriber === "ready",

    /** 接続の状態を受ける (`kvs-connection.mjs` の onStatus)。 */
    connectionStatus(role, value) {
      if (!Object.hasOwn(status, role)) return;
      const before = status[role];
      status[role] = value;
      if (role === "client") {
        if (value === "ready") markUp();
        else markDown("connection");
      }
      if (role === "subscriber" && value === "ready" && before !== "ready") {
        port.resubscribe().catch(() => {
          // 次につながったときにまた送る。
        });
      }
      if (role === "subscriber" && before !== value) {
        for (const watcher of listeningWatchers) {
          try {
            watcher(value === "ready");
          } catch {
            // 見張りの失敗で状態の受け取りを止めない。
          }
        }
      }
    },

    /** 購読の生き死にを見張る。 返す関数で外す。 */
    onListening(watcher) {
      listeningWatchers.add(watcher);
      return () => listeningWatchers.delete(watcher);
    },

    /**
     * 口の操作を 1 つ行う。 失敗しても投げず `fallback` を返す。
     * `label` は記録に残す操作の名前 (固定の文字列)。
     */
    async call(label, operation, fallback = null) {
      try {
        const result = await operation(port);
        markUp();
        return result;
      } catch (error) {
        if (error instanceof KvsSchemaError) {
          // コードの誤り。 中身 (値) は記録しない。 理由の文は固定の名前と項目名だけ。
          log("kvs_write_rejected", { operation: label, reason: error.message }, { level: "error" });
          return fallback;
        }
        markDown(label);
        return fallback;
      }
    },

    /** 購読する。 失敗しても投げない (取りこぼしは呼ぶ側の確認で拾う)。 */
    async subscribe(kind, listener) {
      return kvs.call(`subscribe:${kind}`, (p) => p.subscribe(kind, listener), () => {});
    },

    close,
  };
  return kvs;
}

/**
 * env から KVS を開く。 使わない設定 (既定) なら `NO_KVS`。
 *
 * @param options.prefix キーの接頭辞 (テストだけが `test:...:` を渡す)
 * @param options.connect 接続を作る (テストで差し替える)
 */
export async function openRevisorKvs({
  env = process.env,
  target = resolveKvsTarget(env),
  prefix = PRODUCTION_KEY_PREFIX,
  connect = openKvsConnections,
  log = serviceLog,
  Redis,
} = {}) {
  if (target.kind !== "kvs") return NO_KVS;
  // 接頭辞は接続する前に確かめる (断ったときに接続を残さない)。
  checkKeyPrefix(prefix);
  let kvs = null;
  const pending = [];
  const connections = await connect(target, {
    Redis,
    onStatus: (role, value) => (kvs ? kvs.connectionStatus(role, value) : pending.push([role, value])),
  });
  const port = createKvsPort({ client: connections.client, subscriber: connections.subscriber, prefix });
  kvs = createRevisorKvs({ port, close: () => connections.close(), log });
  for (const [role, value] of pending) kvs.connectionStatus(role, value);
  return kvs;
}
