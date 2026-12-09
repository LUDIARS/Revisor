import {
  channelSpec,
  checkHashFields,
  checkMessage,
  checkStringValue,
  checkTtl,
  KvsSchemaError,
  keyName,
  parseMessage,
  readHashFields,
} from "./kvs-schema.mjs";

// Revisor から KVS へ触る唯一の口 (spec/feature/kvs-signals.md の SPEC-KVS-SIGNALS-PORT)。
//
// - キーと通り道は必ず接頭辞の下に置く。 本番は `revisor:`、テストは `@ludiars/test-db` が渡す
//   `test:...:` だけを受け付ける (Garnet の ACL はキーのパターンを持たないので、ここで守る)。
// - 書くものは `kvs-schema.mjs` の許可リストを通ったものだけ。 キーの書き込みは TTL が要る。
//   断るときは KvsSchemaError を投げ、KVS には何も送らない。
// - 生のコマンド (client) は外へ出さない。
//
// client は ioredis の形 (set / get / del / pexpire / hgetall / multi / publish) を持つもの。
// テストでは偽の実装を渡す。 subscriber は購読専用の接続 (subscribe / on("message"))。

export const PRODUCTION_KEY_PREFIX = "revisor:";
// `@ludiars/test-db` の `uniqueKeyPrefix` が作る形 (その道具の掃除が受け付ける形と同じ)。
const TEST_KEY_PREFIX = /^test:[a-z0-9_:-]+:$/;

/** 接頭辞を確かめる。 本番の `revisor:` か、テストの道具の `test:...:` だけ。 */
export function checkKeyPrefix(prefix) {
  if (prefix === PRODUCTION_KEY_PREFIX || (typeof prefix === "string" && TEST_KEY_PREFIX.test(prefix))) {
    return prefix;
  }
  throw new KvsSchemaError("The KVS key prefix must be 'revisor:' or a test prefix 'test:...:'.");
}

/**
 * 口を作る。
 *
 * @param options.client      コマンドを送る接続
 * @param options.subscriber  購読専用の接続 (無ければ購読できない)
 * @param options.prefix      キーの接頭辞 (既定 `revisor:`)
 */
export function createKvsPort({ client, subscriber = null, prefix = PRODUCTION_KEY_PREFIX }) {
  if (!client) throw new TypeError("A KVS port needs a client.");
  const keyPrefix = checkKeyPrefix(prefix);
  const fullKey = (kind, id) => `${keyPrefix}${keyName(kind, id)}`;
  const fullChannel = (kind) => `${keyPrefix}${channelSpec(kind).channel}`;
  const handlers = new Map();

  if (subscriber) {
    subscriber.on("message", (channel, raw) => {
      const entry = handlers.get(channel);
      if (!entry) return;
      // 許可リストに合わないメッセージは捨てる (別のものが同じ通り道に書いても受けない)。
      const message = parseMessage(entry.kind, raw);
      if (message === null) return;
      for (const handler of entry.listeners) {
        try {
          handler(message);
        } catch {
          // 受け手の失敗で、ほかの受け手と購読を止めない。
        }
      }
    });
  }

  return Object.freeze({
    prefix: keyPrefix,

    /** 文字列のキーを TTL 付きで書く。 `onlyIfAbsent` は NX。 書けたら true。 */
    async setString(kind, id, value, { ttlMs, onlyIfAbsent = false } = {}) {
      const key = fullKey(kind, id);
      checkStringValue(kind, value);
      const ttl = checkTtl(kind, ttlMs);
      const args = [key, value, "PX", ttl, ...(onlyIfAbsent ? ["NX"] : [])];
      return (await client.set(...args)) === "OK";
    },

    async getString(kind, id) {
      const value = await client.get(fullKey(kind, id));
      if (value === null || value === undefined) return null;
      try {
        return checkStringValue(kind, value);
      } catch {
        return null;
      }
    },

    /** TTL を延ばす (キーが無ければ false)。 */
    async extend(kind, id, { ttlMs } = {}) {
      const key = fullKey(kind, id);
      return (await client.pexpire(key, checkTtl(kind, ttlMs))) === 1;
    },

    async remove(kind, id) {
      return (await client.del(fullKey(kind, id))) > 0;
    },

    /**
     * hash を書き換え、TTL を付け直す。 中身の入れ替えと TTL は 1 つの MULTI で送る
     * (TTL の無い hash が残る隙を作らない)。
     */
    async writeHash(kind, id, fields, { ttlMs } = {}) {
      const key = fullKey(kind, id);
      checkHashFields(kind, fields);
      const ttl = checkTtl(kind, ttlMs);
      const flat = Object.entries(fields).flatMap(([name, value]) => [name, String(value)]);
      const results = await client.multi().del(key).hset(key, ...flat).pexpire(key, ttl).exec();
      for (const [error] of results ?? []) {
        if (error) throw error;
      }
      return true;
    },

    /** hash を読む。 許可した項目だけを返す。 無ければ null。 */
    async readHash(kind, id) {
      const stored = await client.hgetall(fullKey(kind, id));
      if (!stored || Object.keys(stored).length === 0) return null;
      return readHashFields(kind, stored);
    },

    async publish(kind, message) {
      checkMessage(kind, message);
      return client.publish(fullChannel(kind), JSON.stringify(message));
    },

    /**
     * 通り道を購読する。 返す関数で受け手を外す。 SUBSCRIBE の完了は待たない (KVS が落ちていても
     * 呼ぶ側を止めない)。 届かなかった購読は、購読の接続がつながったときに `resubscribe` が送り直す。
     */
    async subscribe(kind, listener) {
      if (!subscriber) throw new TypeError("This KVS port has no subscriber connection.");
      const channel = fullChannel(kind);
      let entry = handlers.get(channel);
      if (!entry) {
        entry = { kind, listeners: new Set() };
        handlers.set(channel, entry);
      }
      entry.listeners.add(listener);
      Promise.resolve(subscriber.subscribe(channel)).catch(() => {
        // つながったときに送り直す。
      });
      return () => entry.listeners.delete(listener);
    },

    /** 受け手の居る通り道を購読し直す (購読の接続がつながり直したとき)。 */
    async resubscribe() {
      const channels = [...handlers.entries()]
        .filter(([, entry]) => entry.listeners.size > 0)
        .map(([channel]) => channel);
      if (subscriber && channels.length > 0) await subscriber.subscribe(...channels);
      return channels.length;
    },
  });
}
