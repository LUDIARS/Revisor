/**
 * キュー確認 (`jobs.state()`) と取り出し (`jobs.claimNext()`) が失敗したときの
 * 再確認の間隔と、諦める条件を決める。
 *
 * 失敗は DB 側の一時的な不調 (SQLite の NOMEM や busy) であることが多い。
 * 1 回の失敗でワーカーを終わらせると、走っている審査まで段階プールの close に
 * 巻き込まれる。間隔を伸ばしながら確かめ直し、続くようなら諦めを呼び手に伝える。
 * 走っている審査をどう守るかは呼び手 (drain) の責務で、ここは数えるだけ。
 *
 * @implements SPEC-DAEMONLESS-QUEUE-READ-BACKOFF
 */

export const DEFAULT_QUEUE_READ_POLICY = Object.freeze({
  /** 最初の再確認までの待ち。drain の通常の確認間隔と同じ。 */
  initialDelayMs: 250,
  /** 待ちの上限。これより長くすると、直ったあとの拾い直しが遅れる。 */
  maxDelayMs: 30_000,
  multiplier: 2,
  /** 連続でこの回数失敗したら諦める (250 ms から伸ばすと約 7 分)。 */
  maxConsecutiveFailures: 20,
  /** 最初の失敗からこの時間が過ぎても直らなければ、回数に関係なく諦める。 */
  maxFailureDurationMs: 10 * 60_000,
});

/** 諦めたことを呼び手に伝える。原因のエラーは cause に持つ。 */
export class QueueReadUnavailableError extends Error {
  constructor({ operation, consecutiveFailures, elapsedMs, cause }) {
    super(
      `Review queue ${operation} kept failing: ${consecutiveFailures} consecutive failure(s)`
      + ` over ${elapsedMs} ms.`,
      { cause },
    );
    this.name = "QueueReadUnavailableError";
    this.operation = operation;
    this.consecutiveFailures = consecutiveFailures;
    this.elapsedMs = elapsedMs;
  }
}

function positiveNumber(value, name) {
  if (!Number.isFinite(value) || value <= 0) {
    throw new TypeError(`Queue read policy ${name} must be a positive number.`);
  }
  return value;
}

function resolvePolicy(policy) {
  const merged = { ...DEFAULT_QUEUE_READ_POLICY, ...policy };
  for (const key of Object.keys(DEFAULT_QUEUE_READ_POLICY)) positiveNumber(merged[key], key);
  if (merged.multiplier < 1) throw new TypeError("Queue read policy multiplier must be at least 1.");
  if (merged.maxDelayMs < merged.initialDelayMs) {
    throw new TypeError("Queue read policy maxDelayMs must not be shorter than initialDelayMs.");
  }
  if (!Number.isInteger(merged.maxConsecutiveFailures)) {
    throw new TypeError("Queue read policy maxConsecutiveFailures must be an integer.");
  }
  return merged;
}

/**
 * ログに出してよいエラーの種類だけを取り出す。メッセージは出さない。
 * SQLite の制約違反などはメッセージに値を含むことがあり、PR の本文や差分が
 * 混ざりうるため。`errstr` は SQLite がエラーコードから決める定型文なので出す。
 */
export function describeQueueReadError(error) {
  if (!error || typeof error !== "object") return { errorName: typeof error };
  const kind = { errorName: typeof error.name === "string" ? error.name : "Error" };
  if (typeof error.code === "string") kind.errorCode = error.code;
  if (Number.isInteger(error.errcode)) kind.sqliteCode = error.errcode;
  if (typeof error.errstr === "string") kind.sqliteError = error.errstr;
  return kind;
}

export class QueueReadBackoff {
  #policy;
  #failures = 0;
  #firstFailureAt = null;

  constructor(policy = {}) {
    this.#policy = resolvePolicy(policy);
  }

  get consecutiveFailures() {
    return this.#failures;
  }

  /**
   * 失敗を 1 回数え、次に確かめるまでの待ちと、諦めるべきかを返す。
   * @param {number} now 現在時刻 (ms)。テストで決まった値を渡せるよう呼び手が持つ。
   */
  recordFailure(now) {
    this.#failures += 1;
    this.#firstFailureAt ??= now;
    const elapsedMs = Math.max(0, now - this.#firstFailureAt);
    const { initialDelayMs, maxDelayMs, multiplier } = this.#policy;
    const delayMs = Math.min(maxDelayMs, initialDelayMs * multiplier ** (this.#failures - 1));
    const exhausted = this.#failures >= this.#policy.maxConsecutiveFailures
      || elapsedMs >= this.#policy.maxFailureDurationMs;
    return { consecutiveFailures: this.#failures, elapsedMs, delayMs, exhausted };
  }

  /**
   * 成功したら数え直す。直前まで失敗していた回数と時間を返す (失敗していなければ null)。
   */
  recordSuccess(now) {
    if (this.#failures === 0) return null;
    const recovered = {
      consecutiveFailures: this.#failures,
      elapsedMs: Math.max(0, now - this.#firstFailureAt),
    };
    this.#failures = 0;
    this.#firstFailureAt = null;
    return recovered;
  }
}
