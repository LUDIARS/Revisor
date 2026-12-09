import { REVIEW_STAGES } from "../review-stage-progress.mjs";

// KVS に置いてよいものの許可リスト (spec/feature/kvs-signals.md の SPEC-KVS-SIGNALS-SCHEMA)。
//
// 決まり (移行の設計 §2.1 の 3・4、§4.2):
//   - 置くのは内部の ID・件数・状態・時刻だけ。 人の発言・プロンプト・審査の本文・diff・
//     リポジトリ名・人の platform ID は置かない。 pub/sub の中身も同じ。
//   - キーにはすべて TTL を付ける。 種類ごとに TTL の下限と上限を決め、外れる書き込みは断る。
//   - 種類に無い項目、形の合わない値、種類に無い操作は断る。
//
// ここに無い種類は口 (`kvs-port.mjs`) を通らない。 種類を足すときは、この表と
// spec/feature/kvs-signals.md の棚卸しの表を一緒に直す。

/** 許可リストに合わない書き込み・読み取り。 口はこれを投げ、KVS には何も送らない。 */
export class KvsSchemaError extends Error {
  constructor(message) {
    super(message);
    this.name = "KvsSchemaError";
  }
}

const ISO_TIME = /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{1,3})?Z$/;
const UUID = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i;
const HEX_TOKEN = /^[0-9a-f]{16,64}$/;
const COUNT_MAX = 1_000_000;

const isoTime = (value) => typeof value === "string" && ISO_TIME.test(value);
const hexToken = (value) => typeof value === "string" && HEX_TOKEN.test(value);
const count = (value) => Number.isSafeInteger(value) && value >= 0 && value <= COUNT_MAX;
const oneOf = (values) => (value) => values.includes(value);

/** 内部の ID (PR の id は UUID)。 人やリポジトリの名前はここを通らない。 */
export const internalId = (value) => typeof value === "string" && UUID.test(value);

// 段階プールの id (`review-stage-workers.mjs` の STAGE_QUEUES)。 表示の名前は持たない。
export const POOL_QUEUE_IDS = Object.freeze(["anatomia", "tests", "review", "security"]);
const POOL_COUNTERS = Object.freeze(["configured", "fastLaneReserved", "idle", "running", "queued"]);
const POOL_FIELDS = Object.freeze(Object.fromEntries([
  ["updatedAt", isoTime],
  ...POOL_QUEUE_IDS.flatMap((queue) => POOL_COUNTERS.map((counter) => [`${queue}.${counter}`, count])),
]));

export const STAGE_PHASES = Object.freeze(["started", "completed", "ci_started", "ci_result"]);

/**
 * キーの種類。 `key(id)` は接頭辞の後ろに付く名前。 `id` は種類ごとの検査を通ったものだけ。
 *   type    "string" | "hash"
 *   ttlMs   [下限, 上限]
 */
export const KVS_KEYS = Object.freeze({
  // ワーカーの presence。 値は起動ごとの乱数 (誰の印かを見分けるだけ)。
  workerPresence: Object.freeze({
    type: "string",
    key: () => "worker:presence",
    value: hexToken,
    ttlMs: Object.freeze([10_000, 60_000]),
  }),
  // 段階プールの稼働 (段階の id ごとの数と時刻)。
  workerPool: Object.freeze({
    type: "hash",
    key: () => "worker:pool",
    fields: POOL_FIELDS,
    ttlMs: Object.freeze([10_000, 120_000]),
  }),
  // PR 1 件の審査の段階の進み (段階名・局面・時刻)。 id は PR の内部 ID。
  reviewProgress: Object.freeze({
    type: "hash",
    key: (id) => `review:progress:${id}`,
    id: internalId,
    fields: Object.freeze({
      stage: oneOf(REVIEW_STAGES),
      phase: oneOf(STAGE_PHASES),
      at: isoTime,
    }),
    ttlMs: Object.freeze([10_000, 120_000]),
  }),
});

/**
 * pub/sub の通り道。 中身は JSON の object で、`fields` の項目だけを持てる
 * (`required` は必ず要る)。
 */
export const KVS_CHANNELS = Object.freeze({
  // 審査キューに仕事が来た。 取りこぼしても、ワーカーは索引付きの軽い確認で拾う。
  jobsWake: Object.freeze({
    channel: "jobs:wake",
    fields: Object.freeze({ lane: oneOf(["standard", "fast"]), origin: hexToken }),
    required: Object.freeze(["origin"]),
  }),
  // PR の記録が変わった。 PR の id だけ。 受けた側は正本 (状態 DB) から読み直す。
  prChanged: Object.freeze({
    channel: "pr:changed",
    fields: Object.freeze({ pullRequestId: internalId, origin: hexToken }),
    required: Object.freeze(["pullRequestId", "origin"]),
  }),
  // 審査の段階プールの稼働が変わった (UI の再読込の合図)。
  workChanged: Object.freeze({
    channel: "work:changed",
    fields: Object.freeze({ origin: hexToken }),
    required: Object.freeze(["origin"]),
  }),
});

function describe(kind) {
  return `KVS entry '${kind}'`;
}

export function keySpec(kind) {
  const spec = Object.hasOwn(KVS_KEYS, kind) ? KVS_KEYS[kind] : null;
  if (!spec) throw new KvsSchemaError(`Unknown KVS key kind '${kind}'.`);
  return spec;
}

export function channelSpec(kind) {
  const spec = Object.hasOwn(KVS_CHANNELS, kind) ? KVS_CHANNELS[kind] : null;
  if (!spec) throw new KvsSchemaError(`Unknown KVS channel kind '${kind}'.`);
  return spec;
}

/** 種類の名前 (接頭辞の後ろ)。 id の要る種類は id を確かめる。 */
export function keyName(kind, id) {
  const spec = keySpec(kind);
  if (spec.id) {
    if (!spec.id(id)) throw new KvsSchemaError(`${describe(kind)} needs an internal id.`);
    return spec.key(id);
  }
  if (id !== undefined && id !== null) throw new KvsSchemaError(`${describe(kind)} takes no id.`);
  return spec.key();
}

/** TTL が種類の範囲にあるか。 無い・範囲の外は断る。 */
export function checkTtl(kind, ttlMs) {
  const [minimum, maximum] = keySpec(kind).ttlMs;
  if (!Number.isSafeInteger(ttlMs)) {
    throw new KvsSchemaError(`${describe(kind)} must be written with a TTL (ms).`);
  }
  if (ttlMs < minimum || ttlMs > maximum) {
    throw new KvsSchemaError(`${describe(kind)} TTL must be ${minimum}-${maximum} ms.`);
  }
  return ttlMs;
}

export function checkStringValue(kind, value) {
  const spec = keySpec(kind);
  if (spec.type !== "string") throw new KvsSchemaError(`${describe(kind)} is not a string key.`);
  if (!spec.value(value)) throw new KvsSchemaError(`${describe(kind)} has a value of the wrong shape.`);
  return value;
}

function checkFields(label, allowed, fields, { required = [], partial = false } = {}) {
  if (!fields || typeof fields !== "object" || Array.isArray(fields)) {
    throw new KvsSchemaError(`${label} needs an object of fields.`);
  }
  const entries = Object.entries(fields);
  if (entries.length === 0 && !partial) throw new KvsSchemaError(`${label} needs at least one field.`);
  for (const [name, value] of entries) {
    if (!Object.hasOwn(allowed, name)) throw new KvsSchemaError(`${label} does not allow the field '${name}'.`);
    if (!allowed[name](value)) throw new KvsSchemaError(`${label} field '${name}' has a value of the wrong shape.`);
  }
  for (const name of required) {
    if (!Object.hasOwn(fields, name)) throw new KvsSchemaError(`${label} needs the field '${name}'.`);
  }
  return fields;
}

export function checkHashFields(kind, fields) {
  const spec = keySpec(kind);
  if (spec.type !== "hash") throw new KvsSchemaError(`${describe(kind)} is not a hash key.`);
  return checkFields(describe(kind), spec.fields, fields);
}

/** 読んだ hash を、許可した項目と形のものだけにする (数の項目は数に戻す)。 */
export function readHashFields(kind, stored) {
  const spec = keySpec(kind);
  const out = {};
  for (const [name, raw] of Object.entries(stored ?? {})) {
    if (!Object.hasOwn(spec.fields, name)) continue;
    const value = /^\d+$/.test(raw) && spec.fields[name](Number(raw)) ? Number(raw) : raw;
    if (spec.fields[name](value)) out[name] = value;
  }
  return out;
}

export function checkMessage(kind, message) {
  const spec = channelSpec(kind);
  return checkFields(`KVS channel '${kind}'`, spec.fields, message, { required: spec.required });
}

/** 受けたメッセージを確かめる。 合わなければ null (捨てる)。 */
export function parseMessage(kind, raw) {
  try {
    const message = JSON.parse(raw);
    checkMessage(kind, message);
    return message;
  } catch {
    return null;
  }
}
