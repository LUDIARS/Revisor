import { randomUUID } from "node:crypto";
import { existsSync, readFileSync } from "node:fs";
import { basename, dirname, join } from "node:path";
import { RevisorError } from "./errors.mjs";
import { workerLogPath } from "./worker-spawn.mjs";
import { normalizeReviewLane, REVIEW_LANES } from "./review-lane.mjs";
import { resolveStatePath } from "./state-store.mjs";
import {
  backfillJobColumns,
  ensureJobColumns,
  hasUnindexedJobs,
  JOB_SUMMARY_COLUMNS,
  jobSummaryFromRow,
  saveJobRow,
} from "./job-columns.mjs";
import { compactJobs, needsJobCompaction } from "./job-compaction.mjs";
import {
  attachPreviousReview,
  detachPreviousReview,
  dropPreviousReview,
  ensurePreviousReviewTable,
  storePreviousReview,
} from "./job-previous-review.mjs";
import { summarizeSettledRequest } from "./job-request-summary.mjs";
import {
  archiveLegacyJson,
  displaceLegacyJson,
  getMeta,
  openRevisorDatabase,
  resolveDbPath,
  setMeta,
  takeCounter,
  withImmediateTransaction,
} from "./revisor-db.mjs";

// 審査キューの正本。 PR 記録と同じ database に置く — 投入する CLI と実行するワーカーが
// 別プロセスなので、キューが記憶ではなく記録であることが前提になる。 テーブルは PR 記録と
// 分かれており、キューの入れ替えが PR 記録の schema を触ることはない。

// 1 つの job を実行し直す上限。 ワーカーが落ちた分の拾い直しは必要だが、
// 落ち続ける job を無限に拾い直すと、そのままキューが自己増殖する。
const MAX_ATTEMPTS = 2;

const LEGACY_JOBS_FILE = "revisor.jobs.json";
const JOBS_IMPORTED_KEY = "jobs_imported";
const NEXT_FAST_LANE_KEY = "nextFastLaneSequence";

/**
 * キューの座標。 database 本体のパスであり、ワーカーの presence lock / log /
 * 状態ファイルの名前もここから派生する。
 */
export function resolveJobsPath(env = process.env) {
  return resolveDbPath(env);
}

function resolveLegacyJobsPath(env = process.env) {
  return join(dirname(resolveStatePath(env)), LEGACY_JOBS_FILE);
}

function storedFastLaneSequence(job) {
  return Number.isSafeInteger(job.fastLaneSequence) && job.fastLaneSequence > 0
    ? job.fastLaneSequence
    : null;
}

// 旧 JSON の jobs を取り込み可能な形へ正規化する。 lane の欠けた記録は標準レーンへ、
// 順序番号の無い fast job には投入時刻順で番号を振り直す。
function canonicalizeLegacyJobs(value) {
  if (!value || value.version !== 1 || !Array.isArray(value.jobs)) {
    throw new Error("invalid schema");
  }
  for (const job of value.jobs) {
    job.reviewLane = normalizeReviewLane(job.reviewLane ?? job.request?.reviewLane);
    job.request = { ...job.request, reviewLane: job.reviewLane };
    if (job.reviewLane === REVIEW_LANES.FAST && !job.fastLaneEnteredAt) {
      job.fastLaneEnteredAt = job.createdAt;
    }
  }
  let lastSequence = value.jobs.reduce(
    (maximum, job) => Math.max(maximum, storedFastLaneSequence(job) ?? 0),
    0,
  );
  const missing = value.jobs
    .filter((job) => job.reviewLane === REVIEW_LANES.FAST && !storedFastLaneSequence(job))
    .sort((left, right) => {
      const leftTime = left.fastLaneEnteredAt ?? left.createdAt;
      const rightTime = right.fastLaneEnteredAt ?? right.createdAt;
      return leftTime.localeCompare(rightTime);
    });
  for (const job of missing) job.fastLaneSequence = ++lastSequence;
  value.nextFastLaneSequence = Number.isSafeInteger(value.nextFastLaneSequence)
    && value.nextFastLaneSequence > lastSequence
    ? value.nextFastLaneSequence
    : lastSequence + 1;
  return value;
}

function processIsGone(pid) {
  if (!Number.isInteger(pid)) return true;
  try {
    process.kill(pid, 0);
    return false;
  } catch (error) {
    return error.code === "ESRCH";
  }
}

function jobKey(request) {
  return `${request.repository}#${request.number}@${request.headSha}`;
}

function isSettledStatus(status) {
  return status === "completed" || status === "failed";
}

// 取り出し順: fast レーンを先に、 fast はレーンに入った順の番号、 標準は投入時刻。
// 列と索引 (`jobs_queue_order`) だけで決まる。
const CLAIM_ORDER = "CASE WHEN review_lane = 'fast' THEN 0 ELSE 1 END,"
  + " CASE WHEN review_lane = 'fast' THEN fast_lane_sequence END, created_at, id";

export class JobStore {
  #database = null;

  constructor({
    path = resolveJobsPath(),
    legacyPath,
    now = () => new Date().toISOString(),
    createId = randomUUID,
    maxJobs = 200,
  } = {}) {
    this.path = path;
    this.legacyPath = legacyPath ?? resolveLegacyJobsPath();
    this.now = now;
    this.createId = createId;
    this.maxJobs = maxJobs;
  }

  #db() {
    if (this.#database) {
      this.#repairUnindexed(this.#database);
      return this.#database;
    }
    try {
      const displaced = displaceLegacyJson(this.path);
      const database = openRevisorDatabase(this.path);
      ensureJobColumns(database);
      ensurePreviousReviewTable(database);
      this.#importLegacy(database, displaced);
      if (needsJobCompaction(database)) {
        compactJobs(database, (batch) => withImmediateTransaction(database, batch));
      }
      this.#repairUnindexed(database);
      this.#database = database;
    } catch (error) {
      throw new RevisorError(`Revisor job queue is unreadable: ${this.path}`, { cause: error });
    }
    return this.#database;
  }

  /**
   * 列が空の行を埋める。 切り替えの途中で旧コードのプロセスが書いた行が当たる。
   * 確かめるのは索引を引くだけなので、 揃っていれば書き込みロックを取らない。
   */
  #repairUnindexed(database) {
    if (!hasUnindexedJobs(database)) return;
    withImmediateTransaction(database, () => backfillJobColumns(database));
  }

  /** 旧 JSON キューを一度だけ取り込む。 取り込み済みかは database 自身が記憶する。 */
  #importLegacy(database, displaced) {
    let renameLegacyAside = false;
    const imported = withImmediateTransaction(database, () => {
      if (getMeta(database, JOBS_IMPORTED_KEY)) return false;
      let legacy = displaced;
      if (!legacy && this.legacyPath !== this.path && existsSync(this.legacyPath)) {
        legacy = JSON.parse(readFileSync(this.legacyPath, "utf8"));
        renameLegacyAside = true;
      }
      if (legacy) {
        const value = canonicalizeLegacyJobs(legacy);
        for (const job of value.jobs) saveJobRow(database, job);
        setMeta(database, NEXT_FAST_LANE_KEY, value.nextFastLaneSequence);
      }
      setMeta(database, JOBS_IMPORTED_KEY, "1");
      return true;
    });
    if (imported && renameLegacyAside) {
      try {
        archiveLegacyJson(this.legacyPath);
      } catch {
        // 退避できなくても取り込みは確定済み。 残った旧ファイルは二度と読まれない。
      }
    }
  }

  #mutate(run) {
    const database = this.#db();
    return withImmediateTransaction(database, () => run(database));
  }

  // 行の選択は列で行い、 record は選んだ行だけを parse する。 終わった job の request は
  // 要約なので小さいが、 走る前の job は前回の審査の参照を含む審査の入力一式を持つ。
  #jobsWhere(database, condition, ...params) {
    return database.prepare(`SELECT record FROM jobs WHERE ${condition}`).all(...params)
      .map((row) => JSON.parse(row.record));
  }

  #activeJobs(database, statuses = ["queued", "running"]) {
    const placeholders = statuses.map(() => "?").join(", ");
    return this.#jobsWhere(database, `status IN (${placeholders})`, ...statuses);
  }

  #loadJob(database, id) {
    const row = database.prepare("SELECT record FROM jobs WHERE id = ?").get(id);
    return row ? JSON.parse(row.record) : null;
  }

  /** 状態表示・ローテーション用の軽い射影。 列だけを読み、 record には触れない。 */
  #jobSummaries(database) {
    return database.prepare(`SELECT ${JOB_SUMMARY_COLUMNS} FROM jobs`).all().map(jobSummaryFromRow);
  }

  #saveJob(database, job) {
    saveJobRow(database, job);
  }

  /**
   * 終局させて保存する。 終わった job は履歴にだけ使われるので、 request は要約にし、
   * 前回の審査の中身も消す。
   */
  #saveSettled(database, job) {
    job.request = summarizeSettledRequest(job.request);
    dropPreviousReview(database, job.id);
    this.#saveJob(database, job);
  }

  #deleteJob(database, id) {
    database.prepare("DELETE FROM jobs WHERE id = ?").run(id);
    dropPreviousReview(database, id);
  }

  /**
   * 投入する。 同じ (repo, number, head) の job が未終了なら、それが既に求められている
   * 実行なのでそのまま返す。 `force` は終了済み job の履歴を残したまま新しい実行を作る
   * (同一ヘッドの再審査がここで握り潰されず、停滞 job の終局理由も失わないため)。
   *
   * 前回の審査は request に埋めず、 参照と別の表の中身に分けて持つ
   * (`job-previous-review.mjs`)。 返す job には付け戻した形を返す。
   */
  async enqueue(request, { force = false } = {}) {
    const key = jobKey(request);
    return this.#mutate((database) => {
      const matching = this.#jobsWhere(database, "job_key = ?", key)
        .sort((left, right) => right.createdAt.localeCompare(left.createdAt));
      const active = matching.find((job) => job.status === "queued" || job.status === "running");
      if (active) return { job: attachPreviousReview(database, active), created: false };
      if (matching[0] && !force) return { job: matching[0], created: false };
      const timestamp = this.now();
      const reviewLane = normalizeReviewLane(request.reviewLane);
      const detached = detachPreviousReview({ ...request, reviewLane });
      const job = {
        id: this.createId(),
        key,
        localPrId: request.localPrId,
        reviewLane,
        request: detached.request,
        status: "queued",
        attempts: 0,
        claimedPid: null,
        error: null,
        createdAt: timestamp,
        updatedAt: timestamp,
        fastLaneEnteredAt: reviewLane === REVIEW_LANES.FAST
          ? timestamp
          : null,
        fastLaneSequence: reviewLane === REVIEW_LANES.FAST
          ? takeCounter(database, NEXT_FAST_LANE_KEY)
          : null,
      };
      this.#saveJob(database, job);
      if (detached.previousReview) {
        storePreviousReview(database, job.id, detached.request, detached.previousReview, timestamp);
      }
      this.#trim(database);
      return {
        job: { ...job, request: { ...job.request, previousReview: detached.previousReview } },
        created: true,
      };
    });
  }

  /**
   * 実行できる job を 1 つ確保する。 確保と同時に pid を書くので、ワーカーが死んだ job は
   * `reclaimAbandoned` から見分けられる。 選ぶのは列と索引だけで、 record は選んだ
   * 1 件だけを読む。 返す job には前回の審査を付け戻す (ワーカーが審査に使う)。
   */
  async claimNext({ reviewLane = null } = {}) {
    const selectedLane = reviewLane === null ? null : normalizeReviewLane(reviewLane);
    return this.#mutate((database) => {
      const laneCondition = selectedLane === null ? "" : " AND review_lane = ?";
      const params = selectedLane === null ? [] : [selectedLane];
      const candidate = database.prepare(
        `SELECT id FROM jobs WHERE status = 'queued'${laneCondition} ORDER BY ${CLAIM_ORDER} LIMIT 1`,
      ).get(...params);
      if (!candidate) return null;
      const job = this.#loadJob(database, candidate.id);
      job.status = "running";
      job.attempts += 1;
      job.claimedPid = process.pid;
      job.updatedAt = this.now();
      this.#saveJob(database, job);
      return attachPreviousReview(database, job);
    });
  }

  /** @implements SPEC-REVIEW-FAST-LANE-DURABILITY */
  async promote(localPrId) {
    return this.#mutate((database) => {
      const job = this.#jobsWhere(
        database,
        "status = 'queued' AND local_pr_id = ? ORDER BY created_at LIMIT 1",
        localPrId,
      )[0];
      if (!job) {
        throw new RevisorError(`Queued review job for local PR '${localPrId}' was not found.`);
      }
      if (job.reviewLane === REVIEW_LANES.FAST) return job;
      job.reviewLane = REVIEW_LANES.FAST;
      job.request = { ...job.request, reviewLane: REVIEW_LANES.FAST };
      // Promotion joins the tail of the existing fast FIFO instead of jumping
      // ahead based on the older standard-lane submission timestamp.
      const timestamp = this.now();
      job.fastLaneEnteredAt = timestamp;
      job.fastLaneSequence = takeCounter(database, NEXT_FAST_LANE_KEY);
      job.updatedAt = timestamp;
      this.#saveJob(database, job);
      return job;
    });
  }

  async settle(id, { status, error = null }) {
    return this.#mutate((database) => {
      const job = this.#loadJob(database, id);
      if (!job) throw new RevisorError(`Review job '${id}' was not found.`);
      // A worker may finish after an operator has abandoned its job. Terminal
      // state is monotonic: that late completion must not erase the recorded
      // intervention (or resurrect a job reclaimed after worker death).
      if (isSettledStatus(job.status)) return job;
      job.status = status;
      job.error = error;
      job.claimedPid = null;
      job.updatedAt = this.now();
      if (isSettledStatus(status)) this.#saveSettled(database, job);
      else this.#saveJob(database, job);
      return job;
    });
  }

  /**
   * 死んだワーカーが抱えたまま終わった job を拾い直す。
   *
   * ワーカーは短命なので「running なのに保持プロセスが居ない」がそのまま中断の証拠に
   * なり、時間しきい値は要らない。 試行上限を超えたものは queued に戻さず failed で
   * 終局させる — ここを無条件に戻すと、落ち続ける job がキューに永住する。
   */
  async reclaimAbandoned() {
    return this.#mutate((database) => {
      const requeued = [];
      const exhausted = [];
      for (const job of this.#activeJobs(database, ["running"])) {
        if (job.status !== "running" || !processIsGone(job.claimedPid)) continue;
        job.claimedPid = null;
        job.updatedAt = this.now();
        if (job.attempts >= MAX_ATTEMPTS) {
          job.status = "failed";
          // 死因はワーカーの出力にしか出ない。 どこを見ればよいかを文言に含める
          // (これが無かったため、 死んだ事実だけが残って追跡できなかった)。
          // This error is persisted and sent through the lifecycle reporter;
          // never expose the workstation's absolute state path there.
          job.error = `The review worker died ${job.attempts} time(s); Revisor stopped retrying it.`
            + ` See the local ${basename(workerLogPath(this.path))} for the worker output.`;
          this.#saveSettled(database, job);
          exhausted.push(job);
          continue;
        }
        job.status = "queued";
        this.#saveJob(database, job);
        requeued.push(job);
      }
      return { requeued, exhausted };
    });
  }

  /**
   * 進まなくなった job を人手の指示で終局させる。
   *
   * `reclaimAbandoned` は「保持プロセスが死んでいる」ことを中断の証拠にする。 保持者が
   * 短命ワーカーだった頃はそれで足りたが、 いまの保持者はキューを空にするまで生き続ける
   * コーディネータなので、 審査が途中で止まっても保持者は生存し続け、 job は running の
   * まま誰にも拾われない。 その状態では retry も close もガードに弾かれ、 Revisor を
   * 落とす以外の回復手段が無くなる (実例: LUDIARS/Concordia#1269 が 1 時間 running)。
   *
   * 時間しきい値で自動判定はしない — 長い審査を勝手に殺さないという既存方針は保つ。
   * 「止まっている」と判断するのは人間で、 ここはその判断を実行するだけの口。
   *
   * @implements SPEC-MANUAL-STALLED-REVIEW-RECOVERY
   */
  async abandonForLocalPr(localPrId, reason) {
    if (typeof localPrId !== "string" || !localPrId.trim()) {
      throw new RevisorError("Abandoning review jobs requires a local PR id.");
    }
    if (typeof reason !== "string" || !reason.trim()) {
      throw new RevisorError("Abandoning review jobs requires a reason.");
    }
    return this.#mutate((database) => {
      const abandoned = [];
      const candidates = this.#jobsWhere(
        database,
        "status IN ('queued', 'running') AND local_pr_id = ?",
        localPrId,
      );
      for (const job of candidates) {
        job.status = "failed";
        job.error = reason;
        job.claimedPid = null;
        job.updatedAt = this.now();
        this.#saveSettled(database, job);
        abandoned.push(job);
      }
      return abandoned;
    });
  }

  /** 1 件の完全な記録。 走る前の job には前回の審査を付け戻す。 */
  get(id) {
    const database = this.#db();
    const job = this.#loadJob(database, id);
    return job ? attachPreviousReview(database, job) : null;
  }

  /**
   * 全件の記録。 前回の審査の中身は付けない (参照だけ)。 中身が要る処理は
   * {@link get} で 1 件ずつ読むこと。
   */
  list() {
    return this.#jobsWhere(this.#db(), "1 = 1 ORDER BY created_at DESC");
  }

  /**
   * キューの状態。 各 job は表示用の射影 (`request` はリポジトリ・番号・レーンだけ) で、
   * 列だけから作る。 審査の入力本体は含めない。 入力が要る処理は {@link get} で 1 件ずつ読むこと。
   */
  state() {
    const jobs = this.#jobSummaries(this.#db())
      .sort((left, right) => right.createdAt.localeCompare(left.createdAt));
    return {
      queued: jobs.filter((job) => job.status === "queued").length,
      running: jobs.filter((job) => job.status === "running").length,
      lanes: {
        standard: jobs.filter((job) =>
          (job.status === "queued" || job.status === "running")
          && job.reviewLane === REVIEW_LANES.STANDARD).length,
        fast: jobs.filter((job) =>
          (job.status === "queued" || job.status === "running")
          && job.reviewLane === REVIEW_LANES.FAST).length,
      },
      jobs,
    };
  }

  // 終局した job だけを古い順に落とす。 未終了の job を数合わせで消すと、実行中の
  // ワーカーが自分の job を見失う。
  #trim(database) {
    const { count } = database.prepare("SELECT count(*) AS count FROM jobs").get();
    const excess = count - this.maxJobs;
    if (excess <= 0) return;
    const settled = database.prepare(
      "SELECT id FROM jobs WHERE status IN ('completed', 'failed') ORDER BY created_at, id LIMIT ?",
    ).all(excess);
    for (const { id } of settled) this.#deleteJob(database, id);
  }
}
