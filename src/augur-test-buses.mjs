import { existsSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { TEST_CREDENTIAL_ENV } from "./db-credentials.mjs";

// Augur の動作ブロックを、テスト用の DB が要るテストとそれ以外に分けて走らせる計画。
//
// Augur は bus の `env` に挙げた変数だけを子に渡す (`.augur/tests.config.json` の
// `buses.<名前>.env`)。 DB が要るテストは、`TEST_DATABASE_URL` (や `TEST_KVS_URL`) を挙げた
// bus で走らせ、ほかのテストの bus には入れない (Excubitor の spec/feature/test-clusters.md)。
//
// どのテストをどの bus で走らせるかは、台帳 (`.augur/tests.jsonl`) のテストの `tags` に
// `bus:<名前>` を付けて決める。 印の無いテストは `defaultBus` で走る。 ドメインに印の付いた
// テストが無ければ、今までどおりドメインの束 (`--bundle domain:<名前>`) を 1 回だけ走らせる。

const BUS_TAG = /^bus:([A-Za-z0-9_.-]{1,64})$/;
const ELIGIBLE = new Set(["active", "probation"]);

function readJson(path) {
  try {
    return JSON.parse(readFileSync(path, "utf8"));
  } catch {
    return null;
  }
}

function readLedger(path) {
  const records = [];
  for (const line of readFileSync(path, "utf8").split(/\r?\n/)) {
    if (!line.trim()) continue;
    try {
      records.push(JSON.parse(line));
    } catch {
      // 読めない行は Augur 自身が検査で断る。 ここでは分け方の材料にしない。
    }
  }
  return records;
}

function busOf(record) {
  for (const tag of Array.isArray(record?.tags) ? record.tags : []) {
    const match = typeof tag === "string" ? BUS_TAG.exec(tag) : null;
    if (match) return match[1];
  }
  return null;
}

function inDomain(record, domain) {
  const domains = record?.domains ?? {};
  return [...(domains.business ?? []), ...(domains.program ?? [])].includes(domain);
}

/** bus がテスト用の DB・KVS の URL を子に渡すか。 */
function passesTestCredentials(bus) {
  return Array.isArray(bus?.env) && bus.env.some((name) => TEST_CREDENTIAL_ENV.includes(name));
}

/**
 * レビュー用の checkout の Augur の設定から、ドメインごとに走らせる単位を作る。
 *
 * @returns {(domain: string) => Array<{ bundle: string, bus: string | null, database: boolean }>}
 *   `bus` が null の単位は bus を指定しない (設定の defaultBus)。 `database` はテスト用の URL を
 *   渡す単位。
 */
export function augurBusPlanner(worktreePath) {
  const config = readJson(join(worktreePath, ".augur", "tests.config.json"));
  const ledgerPath = join(worktreePath, ".augur", "tests.jsonl");
  const buses = config?.buses && typeof config.buses === "object" ? config.buses : {};
  const eligible = existsSync(ledgerPath)
    ? readLedger(ledgerPath).filter((record) => ELIGIBLE.has(record?.status))
    : [];
  return (domain) => {
    const own = eligible.filter((record) => inDomain(record, domain));
    if (!own.some((record) => busOf(record) !== null)) {
      return [{ bundle: `domain:${domain}`, bus: null, database: false }];
    }
    const groups = new Map();
    for (const record of own) {
      const bus = busOf(record);
      if (!groups.has(bus)) groups.set(bus, []);
      groups.get(bus).push(record.id);
    }
    return [...groups.entries()]
      .sort(([left], [right]) => String(left ?? "").localeCompare(String(right ?? "")))
      .map(([bus, ids]) => ({
        bundle: `ids:${[...ids].sort().join(",")}`,
        bus,
        database: bus !== null && passesTestCredentials(buses[bus]),
      }));
  };
}
