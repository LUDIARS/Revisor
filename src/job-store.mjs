import { randomUUID } from "node:crypto";
import { existsSync, readFileSync } from "node:fs";
import { basename, dirname, join } from "node:path";
import { RevisorError } from "./errors.mjs";
import { DbBoundaryError } from "./db-access-boundary.mjs";
import { workerLogPath } from "./worker-spawn.mjs";
import { normalizeReviewLane, REVIEW_LANES } from "./review-lane.mjs";
import { describeLocation, resolveStatePath } from "./state-store.mjs";
import { primaryKind, resolveDbTarget } from "./db-target.mjs";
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
import { queryOne } from "./db-port.mjs";
import { forUpdate, lockKey } from "./db-row-lock.mjs";
import {
  archiveLegacyJson,
  displaceLegacyJson,
  getMeta,
  openRevisorDb,
  resolveStateAnchorPath,
  setMeta,
  takeCounter,
  unmirrored,
} from "./revisor-db.mjs";

// 審査キューの正本。 PR 記録と同じ database に置く — 投入する CLI と実行するワーカーが
// 別プロセスなので、キューが記憶ではなく記録であることが前提になる。 テーブルは PR 記録と
// 分かれており、キューの入れ替えが PR 記録の schema を触ることはない。

// 1 つの job を実行し直す上限。 ワーカーが落ちた分の拾い直しは必要だが、
// 落ち続ける job を無限に拾い直すと、そのままキューが自己増殖する。
const MAX_ATTEMPTS = 2;

const LEGACY_JOBS_FILE = "revisor.jobs.json";
export const JOBS_IMPORTED_KEY = "jobs_imported";
export const NEXT_FAST_LANE_KEY = "nextFastLaneSequence";

/**
 * キューの座標。 database 本体のパスであり、ワーカーの presence lock / log /
 * 状態ファイルの名前もここから派生する。
 */
export function resolveJobsPath(env = process.env) {
  return resolveStateAnchorPath(env);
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
  #db = null;
  #opening = null;

  constructor({
    path = resolveJobsPath(),
    database = resolveDbTarget(),
    legacyPath,
    now = () => new Date().toISOString(),
    createId = randomUUID,
  } = {}) {
    // `path` は SQLite の DB のファイルで、ワーカーの presence / log の名前の基準でもある
    // (Postgres でも残る)。 `database` はどの実装で開くか。
    this.path = path;
    this.database = database;
    this.legacyPath = legacyPath ?? resolveLegacyJobsPath();
    this.now = now;
    this.createId = createId;
  }

  /** DB を開き、 SQLite の一回きりの移行を済ませる (保存期間の掃除の前に表を揃える)。 */
  async ready() {
    await this.#database();
  }

  /** 開いた口を閉じる。 短命の CLI が使い終えたときに呼ぶ。 */
  async close() {
    const opening = this.#opening;
    this.#db = null;
    this.#opening = null;
    const db = await opening?.catch(() => null);
    await db?.close();
  }

  async #database() {
    if (this.#db) {
      if (this.#sqlite) await this.#repairUnindexed(unmirrored(this.#db));
      return this.#db;
    }
    // 同じプロセスの中で同時に初めて呼ばれても、 開くのは 1 回にする。
    this.#opening ??= this.#open();
    try {
      this.#db = await this.#opening;
    } catch (error) {
      // 開けなかったら次の呼び出しで開き直す (以前の同期版と同じ)。
      this.#opening = null;
      throw error;
    }
    return this.#db;
  }

  async #open() {
    let db = null;
    try {
      // 列と表の整え、旧 JSON の取り込み、一回きりの掃除、列の埋め直しは SQLite の時代の
      // 移行で、SQLite だけで行う。 Postgres は台帳の基準のスキーマから始まる。
      const displaced = this.#sqlite ? displaceLegacyJson(this.path) : null;
      db = await openRevisorDb(this.path, { database: this.database });
      if (this.#sqlite) {
        // 二重書きでは正本の SQLite だけに当て、影へは写さない (`unmirrored`)。
        const local = unmirrored(db);
        await ensureJobColumns(local);
        await ensurePreviousReviewTable(local);
        await this.#importLegacy(local, displaced);
        if (await needsJobCompaction(local)) await compactJobs(local);
        await this.#repairUnindexed(local);
      }
      return db;
    } catch (error) {
      await db?.close().catch(() => {
        // 開いた口の後始末。 元の失敗を優先する。
      });
      // 境界で断られたのは「読めない」のではない。 理由をそのまま返す。
      if (error instanceof DbBoundaryError) throw error;
      throw new RevisorError(`Revisor job queue is unreadable: ${describeLocation(this)}`, { cause: error });
    }
  }

  get #sqlite() {
    return primaryKind(this.database) === "sqlite";
  }

  /**
   * 列が空の行を埋める。 切り替えの途中で旧コードのプロセスが書いた行が当たる。
   * 確かめるのは索引を引くだけなので、 揃っていれば書き込みロックを取らない。
   */
  async #repairUnindexed(db) {
    if (!await hasUnindexedJobs(db)) return;
    await db.transaction((tx) => backfillJobColumns(tx));
  }

  /** 旧 JSON キューを一度だけ取り込む。 取り込み済みかは database 自身が記憶する。 */
  async #importLegacy(db, displaced) {
    let renameLegacyAside = false;
    const imported = await db.transaction(async (tx) => {
      if (await getMeta(tx, JOBS_IMPORTED_KEY)) return false;
      let legacy = displaced;
      if (!legacy && this.legacyPath !== this.path && existsSync(this.legacyPath)) {
        legacy = JSON.parse(readFileSync(this.legacyPath, "utf8"));
        renameLegacyAside = true;
      }
      if (legacy) {
        const value = canonicalizeLegacyJobs(legacy);
        for (const job of value.jobs) await saveJobRow(tx, job);
        await setMeta(tx, NEXT_FAST_LANE_KEY, value.nextFastLaneSequence);
      }
      await setMeta(tx, JOBS_IMPORTED_KEY, "1");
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

  /**
   * 読んでから書く処理を 1 つの書き込みトランザクションで行う。 run は DB 以外を待たないこと。
   * Postgres では全体の書き込み lock を取らず ("rows")、触る行を lock する (`db-row-lock.mjs`)。
   * PR の記録の書き込みと審査キューの書き込みが互いを待たない。
   */
  async #mutate(run) {
    const db = await this.#database();
    return db.transaction(run, { mode: "rows" });
  }

  // 行の選択は列で行い、 record は選んだ行だけを parse する。 終わった job の request は
  // 要約なので小さいが、 走る前の job は前回の審査の参照を含む審査の入力一式を持つ。
  async #jobsWhere(db, condition, params = []) {
    const rows = await db.query(`SELECT record FROM jobs WHERE ${condition}`, params);
    return rows.map((row) => JSON.parse(row.record));
  }

  async #loadJob(db, id, { lock = false } = {}) {
    const row = await queryOne(db, `SELECT record FROM jobs WHERE id = ?${lock ? forUpdate(db) : ""}`, [id]);
    return row ? JSON.parse(row.record) : null;
  }

  /** 状態表示・ローテーション用の軽い射影。 列だけを読み、 record には触れない。 */
  async #jobSummaries(db) {
    return (await db.query(`SELECT ${JOB_SUMMARY_COLUMNS} FROM jobs`)).map(jobSummaryFromRow);
  }

  #saveJob(tx, job) {
    return saveJobRow(tx, job);
  }

  /**
   * 終局させて保存する。 終わった job は履歴にだけ使われるので、 request は要約にし、
   * 前回の審査の中身も消す。
   */
  async #saveSettled(tx, job) {
    job.request = summarizeSettledRequest(job.request);
    await dropPreviousReview(tx, job.id);
    await this.#saveJob(tx, job);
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
    return this.#mutate(async (tx) => {
      // 同じ key の投入を 1 本ずつにし、在る行は lock して最新を読む (終局・取り出しと競らない)。
      await lockKey(tx, "revisor.job-key", key);
      const matching = (await this.#jobsWhere(tx, `job_key = ? ORDER BY id${forUpdate(tx)}`, [key]))
        .sort((left, right) => right.createdAt.localeCompare(left.createdAt));
      const active = matching.find((job) => job.status === "queued" || job.status === "running");
      if (active) return { job: await attachPreviousReview(tx, active), created: false };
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
          ? await takeCounter(tx, NEXT_FAST_LANE_KEY)
          : null,
      };
      await this.#saveJob(tx, job);
      if (detached.previousReview) {
        await storePreviousReview(tx, job.id, detached.request, detached.previousReview, timestamp);
      }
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
    return this.#mutate(async (tx) => {
      const laneCondition = selectedLane === null ? "" : " AND review_lane = ?";
      const params = selectedLane === null ? [] : [selectedLane];
      // 他の取り出し・掃除・更新が持っている行は待たずに飛ばす (Postgres の SKIP LOCKED)。
      const candidate = await queryOne(
        tx,
        `SELECT id FROM jobs WHERE status = 'queued'${laneCondition} ORDER BY ${CLAIM_ORDER} LIMIT 1`
          + forUpdate(tx, { skipLocked: true }),
        params,
      );
      if (!candidate) return null;
      const job = await this.#loadJob(tx, candidate.id);
      job.status = "running";
      job.attempts += 1;
      job.claimedPid = process.pid;
      job.updatedAt = this.now();
      await this.#saveJob(tx, job);
      return attachPreviousReview(tx, job);
    });
  }

  /** @implements SPEC-REVIEW-FAST-LANE-DURABILITY */
  async promote(localPrId) {
    return this.#mutate(async (tx) => {
      const [job] = await this.#jobsWhere(
        tx,
        `status = 'queued' AND local_pr_id = ? ORDER BY created_at LIMIT 1${forUpdate(tx)}`,
        [localPrId],
      );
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
      job.fastLaneSequence = await takeCounter(tx, NEXT_FAST_LANE_KEY);
      job.updatedAt = timestamp;
      await this.#saveJob(tx, job);
      return job;
    });
  }

  async settle(id, { status, error = null }) {
    return this.#mutate(async (tx) => {
      const job = await this.#loadJob(tx, id, { lock: true });
      if (!job) throw new RevisorError(`Review job '${id}' was not found.`);
      // A worker may finish after an operator has abandoned its job. Terminal
      // state is monotonic: that late completion must not erase the recorded
      // intervention (or resurrect a job reclaimed after worker death).
      if (isSettledStatus(job.status)) return job;
      job.status = status;
      job.error = error;
      job.claimedPid = null;
      job.updatedAt = this.now();
      if (isSettledStatus(status)) await this.#saveSettled(tx, job);
      else await this.#saveJob(tx, job);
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
    return this.#mutate(async (tx) => {
      const requeued = [];
      const exhausted = [];
      // 終局しかけの行 (持ち主のワーカーが settle 中) は飛ばす。 次の拾い直しで見る。
      for (const job of await this.#jobsWhere(tx, `status = 'running'${forUpdate(tx, { skipLocked: true })}`)) {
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
          await this.#saveSettled(tx, job);
          exhausted.push(job);
          continue;
        }
        job.status = "queued";
        await this.#saveJob(tx, job);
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
    return this.#mutate(async (tx) => {
      const abandoned = [];
      const candidates = await this.#jobsWhere(
        tx,
        // 行は id の順に lock する (投入と同じ順。 互いに待ち合って止まらないように)。
        `status IN ('queued', 'running') AND local_pr_id = ? ORDER BY id${forUpdate(tx)}`,
        [localPrId],
      );
      for (const job of candidates) {
        job.status = "failed";
        job.error = reason;
        job.claimedPid = null;
        job.updatedAt = this.now();
        await this.#saveSettled(tx, job);
        abandoned.push(job);
      }
      return abandoned;
    });
  }

  /** 1 件の完全な記録。 走る前の job には前回の審査を付け戻す。 */
  async get(id) {
    const db = await this.#database();
    const job = await this.#loadJob(db, id);
    return job ? attachPreviousReview(db, job) : null;
  }

  /**
   * 全件の記録。 前回の審査の中身は付けない (参照だけ)。 中身が要る処理は
   * {@link get} で 1 件ずつ読むこと。
   */
  async list() {
    return this.#jobsWhere(await this.#database(), "1 = 1 ORDER BY created_at DESC");
  }

  /**
   * キューの状態。 各 job は表示用の射影 (`request` はリポジトリ・番号・レーンだけ) で、
   * 列だけから作る。 審査の入力本体は含めない。 入力が要る処理は {@link get} で 1 件ずつ読むこと。
   */
  async state() {
    const jobs = (await this.#jobSummaries(await this.#database()))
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
}
