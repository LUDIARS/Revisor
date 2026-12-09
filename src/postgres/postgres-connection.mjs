// Postgres の接続の束 (postgres.js) を、プロセスの中で URL ごとに 1 つだけ持つ。
//
// 状態 DB の口 (`openRevisorDb`) は、PR 記録・審査キュー・push handoff の台帳がそれぞれ開く。
// 口ごとに接続の束を作ると、サーバとワーカーの数だけ接続が増えるので、同じ URL の口は
// 束を共有し、最後の口が閉じたときに束を閉じる。
//
// driver (postgres.js) を読み込むのはこのファイルだけ (テストで確かめる)。 SQLite で動いている
// 間は読み込まない (本番の node_modules に入っていなくても SQLite の経路は動く)。

const MAX_CONNECTIONS = 5;
const IDLE_TIMEOUT_SECONDS = 30;
const CONNECT_TIMEOUT_SECONDS = 10;
const INT8_OID = 20;

let driverModule = null;

async function loadPostgres() {
  driverModule ??= (await import("postgres")).default;
  return driverModule;
}

/**
 * bigint (int8) は数で受け取る (設計 §5.5)。 件数・連番・ms の時刻は安全な整数に収まる。
 * 収まらない値は黙って丸めずに止める。
 */
function parseInt8(text) {
  const value = Number(text);
  if (!Number.isSafeInteger(value)) throw new RangeError("A bigint value from the database exceeds the safe integer range.");
  return value;
}

function connectionOptions({ readOnly }) {
  return {
    max: MAX_CONNECTIONS,
    idle_timeout: IDLE_TIMEOUT_SECONDS,
    connect_timeout: CONNECT_TIMEOUT_SECONDS,
    // 名前付きの prepared statement を接続に残さない (migration でスキーマが変わるため)。
    prepare: false,
    // NOTICE は値を引用しうるので、どこへも出さない。
    onnotice: () => {},
    types: {
      revisorInt8: { to: INT8_OID, from: [INT8_OID], serialize: (value) => String(value), parse: parseInt8 },
    },
    connection: {
      application_name: readOnly ? "revisor-read-only" : "revisor",
      ...(readOnly ? { default_transaction_read_only: "on" } : {}),
    },
  };
}

const pools = new Map();

function poolKey(url, readOnly) {
  return `${readOnly ? "ro" : "rw"}\n${url}`;
}

/**
 * URL の接続の束を借りる。 返す `{ sql, release }` の release を、口を閉じるときに 1 回呼ぶ。
 * 接続そのものは最初の SQL まで張らない (postgres.js の動き)。
 */
export async function acquirePostgresPool(url, { readOnly = false } = {}) {
  const key = poolKey(url, readOnly);
  let entry = pools.get(key);
  if (!entry) {
    const postgres = await loadPostgres();
    // 読み込みを待つ間に別の口が作っていたら、そちらを使う。
    entry = pools.get(key);
    if (!entry) {
      entry = { sql: postgres(url, connectionOptions({ readOnly })), users: 0 };
      pools.set(key, entry);
    }
  }
  entry.users += 1;
  let released = false;
  return {
    sql: entry.sql,
    async release() {
      if (released) return;
      released = true;
      entry.users -= 1;
      if (entry.users > 0) return;
      if (pools.get(key) === entry) pools.delete(key);
      await entry.sql.end({ timeout: 5 });
    },
  };
}
