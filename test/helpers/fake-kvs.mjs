import { EventEmitter } from "node:events";

// KVS (ioredis の形) の偽の実装。 単体テストで KVS の口に注入する (vi.mock は使わない)。
// メモリの中に文字列と hash を持ち、TTL を時計 (`clock`、既定は止まった時計) で数える。 publish は同じ
// `FakeKvsServer` につながる購読の接続へ届ける。 `down` を立てると、どのコマンドも失敗する。

export class FakeKvsServer {
  constructor({ clock = () => 0 } = {}) {
    this.clock = clock;
    this.entries = new Map();
    this.subscribers = new Set();
    this.published = [];
    this.commands = [];
    this.down = false;
  }

  #live(key) {
    const entry = this.entries.get(key);
    if (!entry) return null;
    if (entry.expiresAt !== null && entry.expiresAt <= this.clock()) {
      this.entries.delete(key);
      return null;
    }
    return entry;
  }

  check(command) {
    this.commands.push(command);
    if (this.down) throw new Error("connection is closed");
  }

  /** 残っているキーと、それぞれの TTL の残り (ms、無ければ null)。 */
  keys() {
    const out = {};
    for (const key of [...this.entries.keys()]) {
      const entry = this.#live(key);
      if (entry) out[key] = entry.expiresAt === null ? null : entry.expiresAt - this.clock();
    }
    return out;
  }

  value(key) {
    return this.#live(key)?.value ?? null;
  }

  set(key, value, ...options) {
    this.check("set");
    const upper = options.map((option) => (typeof option === "string" ? option.toUpperCase() : option));
    if (upper.includes("NX") && this.#live(key)) return null;
    const px = upper.indexOf("PX");
    this.entries.set(key, { value: String(value), expiresAt: px >= 0 ? this.clock() + Number(upper[px + 1]) : null });
    return "OK";
  }

  get(key) {
    this.check("get");
    const entry = this.#live(key);
    return entry && typeof entry.value === "string" ? entry.value : null;
  }

  del(...keys) {
    this.check("del");
    let removed = 0;
    for (const key of keys) {
      if (this.#live(key)) removed += 1;
      this.entries.delete(key);
    }
    return removed;
  }

  pexpire(key, ms) {
    this.check("pexpire");
    const entry = this.#live(key);
    if (!entry) return 0;
    entry.expiresAt = this.clock() + Number(ms);
    return 1;
  }

  hset(key, ...flat) {
    this.check("hset");
    let entry = this.#live(key);
    if (!entry) {
      entry = { value: {}, expiresAt: null };
      this.entries.set(key, entry);
    }
    for (let index = 0; index < flat.length; index += 2) entry.value[flat[index]] = String(flat[index + 1]);
    return flat.length / 2;
  }

  hgetall(key) {
    this.check("hgetall");
    const entry = this.#live(key);
    return entry && typeof entry.value === "object" ? { ...entry.value } : {};
  }

  publish(channel, message) {
    this.check("publish");
    this.published.push({ channel, message });
    let delivered = 0;
    for (const subscriber of this.subscribers) {
      if (subscriber.channels.has(channel)) {
        delivered += 1;
        queueMicrotask(() => subscriber.emit("message", channel, message));
      }
    }
    return delivered;
  }
}

/** コマンドを送る接続。 */
export function fakeClient(server) {
  const client = {
    set: async (...args) => server.set(...args),
    get: async (key) => server.get(key),
    del: async (...keys) => server.del(...keys),
    pexpire: async (key, ms) => server.pexpire(key, ms),
    hgetall: async (key) => server.hgetall(key),
    publish: async (channel, message) => server.publish(channel, message),
    multi() {
      const queued = [];
      const chain = {
        del: (...args) => { queued.push(["del", args]); return chain; },
        hset: (...args) => { queued.push(["hset", args]); return chain; },
        pexpire: (...args) => { queued.push(["pexpire", args]); return chain; },
        exec: async () => {
          server.check("exec");
          return queued.map(([name, args]) => [null, server[name](...args)]);
        },
      };
      return chain;
    },
  };
  return client;
}

/** 購読の接続。 */
export function fakeSubscriber(server) {
  const subscriber = new EventEmitter();
  subscriber.channels = new Set();
  subscriber.subscribe = async (...channels) => {
    server.check("subscribe");
    for (const channel of channels) subscriber.channels.add(channel);
    return subscriber.channels.size;
  };
  server.subscribers.add(subscriber);
  return subscriber;
}

/** 記録を集める serviceLog の形。 */
export function recordingLog() {
  const entries = [];
  const log = (event, detail, options = {}) => entries.push({ event, detail, level: options.level ?? "info" });
  log.entries = entries;
  return log;
}

/** マイクロタスクと即時のタイマーを流す。 */
export function settle() {
  return new Promise((resolve) => setImmediate(resolve));
}
