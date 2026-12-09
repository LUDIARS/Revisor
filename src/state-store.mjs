import { existsSync, readFileSync } from "node:fs";
import { randomUUID } from "node:crypto";
import { basename, dirname, join } from "node:path";
import { resolveConfigPath } from "./config.mjs";
import { DEFAULT_AUGUR_BLOCK_TIMEOUT_MS } from "./augur-block-timeout.mjs";
import { RevisorError } from "./errors.mjs";
import { DbBoundaryError } from "./db-access-boundary.mjs";
import { primaryKind, resolveDbTarget } from "./db-target.mjs";
import { ensurePrListRevision, readPrListRevision } from "./pr-list-revision.mjs";
import { queryOne } from "./db-port.mjs";
import { findRepositoryByRoot } from "./repository-path.mjs";
import {
  archiveLegacyJson,
  displaceLegacyJson,
  getMeta,
  openRevisorDb,
  parseRepositoryRecord,
  resolveStateAnchorPath,
  setMeta,
  takeCounter,
  unmirrored,
} from "./revisor-db.mjs";
import {
  detachAnatomia,
  needsAnatomiaSplit,
  readAnatomia,
  splitInlineAnatomia,
  writeAnatomia,
} from "./pull-request-anatomia.mjs";
import {
  attachReviewReport,
  detachReviewReport,
  needsReviewReportSplit,
  readReviewReport,
  readReviewReports,
  splitInlineReviewReports,
  writeReviewReport,
} from "./pull-request-review-report.mjs";

const STATE_PATH_ENV = "REVISOR_STATE_PATH";
const QA_ELIGIBLE_CHECK_STATUSES = new Set(["queued", "running", "test_ok"]);
const MAX_PULL_REQUEST_EVENTS = 50;
const LEGACY_STATE_FILE = "revisor.state.json";
export const STATE_IMPORTED_KEY = "state_imported";
export const NEXT_PR_NUMBER_KEY = "nextPullRequestNumber";

/** エラーの文に出す置き場。 Postgres の接続 URL は出さない。 */
export function describeLocation(store) {
  const kind = store.database ? primaryKind(store.database) : "sqlite";
  const location = kind === "postgres" ? "the Revisor Postgres database" : store.path;
  return store.database?.kind === "dual" ? `${location} (dual write)` : location;
}

function testWorkflowStatus(checkStatus) {
  return checkStatus === "test_ok" ? "Open / Test OK" : "Open / In Review";
}

/** 旧 JSON state の置き場。 database への取り込み元としてだけ残っている。 */
export function resolveStatePath(env = process.env) {
  return env[STATE_PATH_ENV]
    ?? join(dirname(resolveConfigPath(env)), LEGACY_STATE_FILE);
}

/**
 * 配布済み pre-push hook には旧 `revisor.state.json` のパスが焼き込まれている。
 * hook を再インストールしなくても guard が動くよう、旧パスは同じディレクトリの
 * database へ読み替える。
 */
export function redirectLegacyStorePath(path) {
  return basename(path) === LEGACY_STATE_FILE
    ? join(dirname(path), "revisor.db")
    : path;
}

// v1 はリポジトリごとの連番だった。 番号は横断利用 (Rv#xxx だけで PR を特定して
// ワークフローを回す) が前提になったので、 全リポジトリ共通の 1 本へ振り直す。
function migrateToGlobalNumbering(state) {
  const ordered = [...state.pullRequests].sort((left, right) =>
    left.createdAt.localeCompare(right.createdAt) || left.id.localeCompare(right.id));
  ordered.forEach((pullRequest, index) => {
    pullRequest.number = index + 1;
  });
  return {
    ...state,
    version: 2,
    nextPullRequestNumber: ordered.length + 1,
  };
}

function validateLegacyState(value) {
  if (
    !value
    || (value.version !== 1 && value.version !== 2)
    || !Array.isArray(value.repositories)
    || !Array.isArray(value.pullRequests)
  ) {
    throw new Error("invalid schema");
  }
  if (value.version === 1) return migrateToGlobalNumbering(value);
  if (!Number.isInteger(value.nextPullRequestNumber) || value.nextPullRequestNumber < 1) {
    throw new Error("invalid schema");
  }
  return value;
}

// Legacy JSON and databases predate external verification. Normalize that
// absence at the persistence boundary so every current full PR shape includes
// the field without rewriting imported evidence.
function parsePullRequestRecord(record) {
  const pullRequest = JSON.parse(record);
  return {
    ...pullRequest,
    externalVerification: pullRequest.externalVerification ?? null,
  };
}

/**
 * 本体 record から解析結果 (`anatomia`) と審査レポート本文 (`reviewReport`) を外す。
 * `light` は一覧用の記録 (レポートは版 `reviewReportVersion` だけ持つ)。
 * `inline` / `reportInline` はそれぞれのキーが本体に在ったか (旧コードの書き込み)。
 */
function detachHeavy(record) {
  const anatomia = detachAnatomia(record);
  const report = detachReviewReport(anatomia.light);
  return {
    light: report.light,
    anatomia: anatomia.anatomia,
    inline: anatomia.inline,
    reviewReport: report.reviewReport,
    reportInline: report.inline,
  };
}

/**
 * 解析結果と審査レポートを付け戻した完全な記録。 本体に残っている値 (旧コードの書き込み)
 * があればそれを、 無ければ別テーブルの値を使う。 どちらにも無ければキーを作らない。
 */
async function attachHeavy(loaded, db, id) {
  const anatomia = loaded.inline ? loaded.anatomia : await readAnatomia(db, id);
  const reviewReport = loaded.reportInline ? loaded.reviewReport : await readReviewReport(db, id);
  const record = attachReviewReport(loaded.light, reviewReport);
  return anatomia === undefined ? record : { ...record, anatomia };
}

function saveRepositoryRow(tx, record) {
  return tx.exec(
    "INSERT INTO repositories (id, record) VALUES (?, ?)"
    + " ON CONFLICT(id) DO UPDATE SET record = excluded.record",
    [record.id, JSON.stringify(record)],
  );
}

function savePullRequestRow(tx, id, record) {
  return tx.exec(
    "INSERT INTO pull_requests (id, record) VALUES (?, ?)"
    + " ON CONFLICT(id) DO UPDATE SET record = excluded.record",
    [id, JSON.stringify(record)],
  );
}

export class LocalPrStore {
  #db = null;
  #opening = null;

  /** DB を開き、 SQLite の一回きりの移行を済ませる (保存期間の掃除の前に表を揃える)。 */
  async ready() {
    await this.#database();
  }

  /** Release the connection owned by short-lived CLI operations. */
  async close() {
    const opening = this.#opening;
    this.#db = null;
    this.#opening = null;
    const db = await opening?.catch(() => null);
    await db?.close();
  }

  constructor({
    path = resolveStateAnchorPath(),
    database = resolveDbTarget(),
    legacyPath,
    now = () => new Date().toISOString(),
    createId = randomUUID,
    onEvent = () => {},
  } = {}) {
    // `path` は SQLite の DB のファイルで、置き場の基準でもある (Postgres でも残る。
    // revisor-db.mjs の resolveStateAnchorPath)。 `database` はどの実装で開くか。
    this.path = path;
    this.database = database;
    this.legacyPath = legacyPath
      ?? process.env[STATE_PATH_ENV]
      ?? join(dirname(path), LEGACY_STATE_FILE);
    this.now = now;
    this.createId = createId;
    this.onEvent = onEvent;
  }

  async #database() {
    if (this.#db) return this.#db;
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
      // SQLite の時代の一回きりの移行 (旧 JSON の取り込み、解析結果とレポートの別表への分離) と
      // 一覧の版の trigger は SQLite だけで行う。 Postgres は台帳の基準のスキーマから始まり、
      // 既存のデータは写しの道具 (R-7) が移す。
      // 二重書きでは正本が SQLite のときだけ当て、影へは写さない (`unmirrored`)。
      const sqlite = primaryKind(this.database) === "sqlite";
      // 同じパスに旧 JSON が居る場合は database を作る前に読む必要がある
      // (JSON の上に SQLite は開けない)。 妥当な JSON だけが退避される。
      const displaced = sqlite ? displaceLegacyJson(this.path) : null;
      db = await openRevisorDb(this.path, { database: this.database });
      if (sqlite) {
        const local = unmirrored(db);
        await ensurePrListRevision(local);
        await this.#importLegacy(local, displaced);
        await this.#splitAnatomia(local);
        await this.#splitReviewReports(local);
      }
      return db;
    } catch (error) {
      await db?.close().catch(() => {
        // 開いた口の後始末。 元の失敗を優先する。
      });
      // 境界で断られたのは「読めない」のではない。 理由をそのまま返す。
      if (error instanceof DbBoundaryError) throw error;
      throw new RevisorError(`Revisor state is unreadable: ${describeLocation(this)}`, { cause: error });
    }
  }

  /** 旧 JSON state を一度だけ取り込む。 取り込み済みかは database 自身が記憶する。 */
  async #importLegacy(db, displaced) {
    let renameLegacyAside = false;
    const imported = await db.transaction(async (tx) => {
      if (await getMeta(tx, STATE_IMPORTED_KEY)) return false;
      let legacy = displaced;
      if (!legacy && this.legacyPath !== this.path && existsSync(this.legacyPath)) {
        legacy = JSON.parse(readFileSync(this.legacyPath, "utf8"));
        renameLegacyAside = true;
      }
      if (legacy) {
        const state = validateLegacyState(legacy);
        for (const record of state.repositories) await saveRepositoryRow(tx, record);
        for (const record of state.pullRequests) await savePullRequestRow(tx, record.id, record);
        await setMeta(tx, NEXT_PR_NUMBER_KEY, state.nextPullRequestNumber);
      }
      await setMeta(tx, STATE_IMPORTED_KEY, "1");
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
   * 本体に入っている解析結果を別テーブルへ一度だけ移す。 移行済みかは読むだけで判定し、
   * 済んだ database を開くたびに書き込みロックを取らない (審査ワーカーは頻繁に開く)。
   */
  async #splitAnatomia(db) {
    if (!await needsAnatomiaSplit(db)) return;
    await db.transaction((tx) => splitInlineAnatomia(tx));
  }

  /**
   * 本体に入っている審査レポート本文を別テーブルへ一度だけ移す。 判定は読むだけ。
   * 全件を 1 トランザクションにすると書き込みロックを数十秒握るので、 小分けに移す。
   */
  async #splitReviewReports(db) {
    if (!await needsReviewReportSplit(db)) return;
    await splitInlineReviewReports(db);
  }

  /** 読んでから書く処理を 1 つの書き込みトランザクションで行う。 run は DB 以外を待たないこと。 */
  async #mutate(run) {
    const db = await this.#database();
    return db.transaction(run);
  }

  async #allRepositories(db) {
    return (await db.query("SELECT record FROM repositories"))
      .map((row) => parseRepositoryRecord(row.record));
  }

  async #findRepositoryRecord(db, repository) {
    const key = String(repository).toLowerCase();
    return (await this.#allRepositories(db))
      .find((candidate) => candidate.repository.toLowerCase() === key) ?? null;
  }

  /**
   * 一覧用の記録。 解析結果 (`anatomia`) と審査レポート本文 (`reviewReport`) は持たず、
   * レポートは版 (`reviewReportVersion`) だけ — 本文は単一 PR の取得で読む。
   */
  async #allPullRequests(db) {
    return (await db.query("SELECT record FROM pull_requests"))
      .map((row) => detachHeavy(parsePullRequestRecord(row.record)).light);
  }

  async #loadPullRequest(db, id) {
    const row = await queryOne(db, "SELECT record FROM pull_requests WHERE id = ?", [id]);
    return row ? detachHeavy(parsePullRequestRecord(row.record)) : null;
  }

  async #getPullRequestRecord(db, id) {
    const loaded = await this.#loadPullRequest(db, id);
    return loaded ? attachHeavy(loaded, db, id) : null;
  }

  /**
   * 記録を保存する。 解析結果は `anatomiaTouched`、 審査レポートは `reviewReportTouched`
   * のときだけ書き直す — 状態遷移やイベント追記のたびに数 MB を書き直さないため。
   */
  async #savePullRequest(tx, record, { anatomiaTouched = true, reviewReportTouched = true } = {}) {
    const { light, anatomia, reviewReport } = detachHeavy(record);
    await savePullRequestRow(tx, record.id, light);
    const blobOptions = { attemptId: record.jobId ?? null, at: this.now() };
    if (anatomiaTouched) await writeAnatomia(tx, record.id, anatomia, blobOptions);
    if (reviewReportTouched) await writeReviewReport(tx, record.id, reviewReport, blobOptions);
  }

  /** 一覧の `include=reviewReport` 用。 指定した PR の本文だけを読む。 */
  async readReviewReports(ids) {
    return readReviewReports(await this.#database(), ids);
  }

  emitPullRequest(type, record) {
    try {
      this.onEvent({
        type,
        pullRequestId: record.id,
        repository: record.repository,
        number: record.number,
        status: record.status,
        checkStatus: record.checkStatus,
        updatedAt: record.updatedAt,
      });
    } catch {
      // Persistence succeeded already; an observer is never allowed to undo it.
    }
  }

  async registerRepository(repository) {
    return this.#mutate(async (tx) => {
      const timestamp = this.now();
      const existing = await this.#findRepositoryRecord(tx, repository.repository);
      if (existing) {
        const merged = {
          ...existing,
          ...repository,
          id: existing.id,
          createdAt: existing.createdAt,
          updatedAt: timestamp,
        };
        await saveRepositoryRow(tx, merged);
        return merged;
      }
      const record = {
        id: this.createId(),
        augurBlockTimeoutMs: DEFAULT_AUGUR_BLOCK_TIMEOUT_MS,
        ...repository,
        pushGuard: null,
        createdAt: timestamp,
        updatedAt: timestamp,
      };
      await saveRepositoryRow(tx, record);
      return record;
    });
  }

  // 公開ワークフローだけを差し替える。 再登録 (`repo register`) を通すと test_cases
  // など登録本文の全項目を書き直す必要があり、 属性 1 つの変更には重すぎる。
  async updateRepositoryWorkflow(repository, workflow) {
    return this.#mutate(async (tx) => {
      const existing = await this.#findRepositoryRecord(tx, repository);
      if (!existing) return null;
      existing.workflow = workflow;
      existing.updatedAt = this.now();
      await saveRepositoryRow(tx, existing);
      return existing;
    });
  }

  async updateRepositoryNotify(repository, notify) {
    return this.#mutate(async (tx) => {
      const existing = await this.#findRepositoryRecord(tx, repository);
      if (!existing) return null;
      existing.notify = notify;
      existing.updatedAt = this.now();
      await saveRepositoryRow(tx, existing);
      return existing;
    });
  }

  async getRepository(repository) {
    return this.#findRepositoryRecord(await this.#database(), repository);
  }

  async findRepositoryByPath(rootPath) {
    return findRepositoryByRoot(await this.#allRepositories(await this.#database()), rootPath);
  }

  async listRepositories() {
    return (await this.#allRepositories(await this.#database()))
      .sort((left, right) => left.repository.localeCompare(right.repository));
  }

  async createPullRequest(pullRequest) {
    return (await this.#persistPullRequest(pullRequest, { deduplicate: false })).pullRequest;
  }

  /** @implements SPEC-DAEMONLESS-PROCESS-LOCKS */
  async createPullRequestIfAbsent(pullRequest) {
    return this.#persistPullRequest(pullRequest, { deduplicate: true });
  }

  /** @implements SPEC-DAEMONLESS-PROCESS-LOCKS */
  async #persistPullRequest(pullRequest, { deduplicate }) {
    const outcome = await this.#mutate(async (tx) => {
      if (deduplicate) {
        const existing = (await this.#allPullRequests(tx)).find((candidate) =>
          candidate.status === "open"
          && candidate.repository.toLowerCase() === pullRequest.repository.toLowerCase()
          && candidate.headSha.toLowerCase() === pullRequest.headSha.toLowerCase());
        if (existing) {
          // 相乗り先は再投入に使われるので、 引き継ぐ段階の成果まで揃えて返す。
          return { pullRequest: await this.#getPullRequestRecord(tx, existing.id), created: false };
        }
      }
      const timestamp = this.now();
      const number = await takeCounter(tx, NEXT_PR_NUMBER_KEY);
      const record = {
        id: this.createId(),
        number,
        ...pullRequest,
        status: "open",
        checkStatus: "queued",
        mergeCommitSha: null,
        mergeError: null,
        lifecycleEvents: [],
        releaseTag: null,
        releaseUrl: null,
        // GitHub まで届いたか保留中か。 マージするまでどちらでもない。
        publication: null,
        deferredPublishReason: null,
        publishedAt: null,
        externalVerification: null,
        createdAt: timestamp,
        updatedAt: timestamp,
      };
      await this.#savePullRequest(tx, record);
      return { pullRequest: record, created: true };
    });
    if (outcome.created) this.emitPullRequest("pull_request.created", outcome.pullRequest);
    return outcome;
  }

  async getPullRequest(id) {
    return this.#getPullRequestRecord(await this.#database(), id);
  }

  /** 1 件の解析結果だけ。 一覧の記録から提案を導くときに使う。 無ければ null。 */
  async getPullRequestAnatomia(id) {
    const db = await this.#database();
    const loaded = await this.#loadPullRequest(db, id);
    if (!loaded) return null;
    return (loaded.inline ? loaded.anatomia : await readAnatomia(db, id)) ?? null;
  }

  /**
   * 同じリポジトリ・同じ head で既にマージ済みの PR。応答の届かなかった提出の再送が、
   * 先の PR のマージ後に届いても新しい PR を作らないために使う。
   */
  async findMergedPullRequestByHead(repository, headSha) {
    const db = await this.#database();
    const found = (await this.#allPullRequests(db)).find((candidate) =>
      candidate.status === "merged"
      && candidate.repository.toLowerCase() === repository.toLowerCase()
      && candidate.headSha.toLowerCase() === headSha.toLowerCase());
    return found ? this.#getPullRequestRecord(db, found.id) : null;
  }

  async findExactPullRequest(repository, headSha) {
    const db = await this.#database();
    const found = (await this.#allPullRequests(db)).find((candidate) =>
      candidate.status === "open"
      && candidate.repository.toLowerCase() === repository.toLowerCase()
      && candidate.headSha.toLowerCase() === headSha.toLowerCase());
    return found ? this.#getPullRequestRecord(db, found.id) : null;
  }

  /**
   * 一覧。 記録は解析結果 (`anatomia`) を持たない。 解析結果が要る処理は
   * {@link getPullRequest} で 1 件ずつ読むこと。
   */
  async listPullRequests() {
    return (await this.#allPullRequests(await this.#database()))
      .sort((left, right) => right.createdAt.localeCompare(left.createdAt));
  }

  /**
   * 一覧に関係する永続状態の版。trigger が自/他接続の commit と同時に進める。
   * 同じ database の jobs だけが変わっても、PR 一覧は再構築しない。
   */
  async listVersion() {
    return readPrListRevision(await this.#database());
  }

  async updatePullRequest(id, patch) {
    return this.updatePullRequestWith(id, () => patch);
  }

  /**
   * `createPatch` はトランザクションの中で呼ぶ同期の関数。 DB 以外を待たせないため、
   * Promise を返したら書かずに失敗させる。
   *
   * @implements SPEC-DAEMONLESS-PROCESS-LOCKS
   */
  async updatePullRequestWith(id, createPatch) {
    const outcome = await this.#mutate(async (tx) => {
      const loaded = await this.#loadPullRequest(tx, id);
      if (!loaded) throw new RevisorError(`Local PR '${id}' was not found.`);
      const record = await attachHeavy(loaded, tx, id);
      // patch 関数へはコピーを渡す。 返り値だけが反映され、引数への直接変更は捨てられる
      // — という契約を JSON ファイル時代から変えない。
      const patch = createPatch(structuredClone(record));
      if (typeof patch?.then === "function") {
        throw new TypeError("A pull request patch must be computed synchronously inside the transaction.");
      }
      if (!patch || Object.keys(patch).length === 0) {
        return { pullRequest: record, updated: false };
      }
      const merged = { ...record, ...patch, id: record.id, updatedAt: this.now() };
      // 本体に残っていた解析結果・レポート本文は、 この書き込みで別テーブルへ移す。
      await this.#savePullRequest(tx, merged, {
        anatomiaTouched: loaded.inline || Object.hasOwn(patch, "anatomia"),
        reviewReportTouched: loaded.reportInline || Object.hasOwn(patch, "reviewReport"),
      });
      return { pullRequest: merged, updated: true };
    });
    if (outcome.updated) this.emitPullRequest("pull_request.updated", outcome.pullRequest);
    return outcome.pullRequest;
  }

  /**
   * イベントを 1 つ足す。 大きな塊 (解析結果・レポート本文) は読まない (遅れて読む)。 返す記録は
   * 一覧用の形 (塊を持たない)。 本体に塊が残っている旧形式の記録だけ、 付けて別の表へ移す。
   */
  async appendPullRequestEvent(id, event) {
    const updated = await this.#mutate(async (tx) => {
      const loaded = await this.#loadPullRequest(tx, id);
      if (!loaded) throw new RevisorError(`Local PR '${id}' was not found.`);
      const legacyInline = loaded.inline || loaded.reportInline;
      // 塊を本体に持たない記録は、一覧用の形 (レポートの版を含む) のまま書き直す。
      const record = legacyInline ? await attachHeavy(loaded, tx, id) : loaded.light;
      const lifecycleEvents = Array.isArray(record.lifecycleEvents)
        ? record.lifecycleEvents
        : [];
      lifecycleEvents.push({
        event: String(event.event),
        message: String(event.message),
        tone: String(event.tone ?? "idle"),
        at: this.now(),
      });
      record.lifecycleEvents = lifecycleEvents.slice(-MAX_PULL_REQUEST_EVENTS);
      record.updatedAt = this.now();
      if (!legacyInline) {
        await savePullRequestRow(tx, id, record);
        return attachReviewReport(record, undefined);
      }
      await this.#savePullRequest(tx, record, {
        anatomiaTouched: loaded.inline,
        reviewReportTouched: loaded.reportInline,
      });
      return record;
    });
    this.emitPullRequest("pull_request.updated", updated);
    return updated;
  }

  async updatePushGuard(repository, pushGuard) {
    return this.#mutate(async (tx) => {
      const record = await this.#findRepositoryRecord(tx, repository);
      if (!record) throw new RevisorError(`Repository '${repository}' is not registered.`);
      record.pushGuard = pushGuard;
      record.updatedAt = this.now();
      await saveRepositoryRow(tx, record);
      return record;
    });
  }

  async testWorkflowProducts() {
    const db = await this.#database();
    // リポジトリと PR は別テーブルになったので、同じスナップショットで読む。
    const { repositories, pullRequests } = await db.transaction(async (tx) => ({
      repositories: await this.#allRepositories(tx),
      pullRequests: await this.#allPullRequests(tx),
    }), { mode: "read" });
    return repositories.flatMap((repository) => {
      const latest = pullRequests
        .filter((pullRequest) =>
          pullRequest.repository.toLowerCase() === repository.repository.toLowerCase()
          && pullRequest.status === "open"
          && QA_ELIGIBLE_CHECK_STATUSES.has(pullRequest.checkStatus))
        .sort((left, right) => right.updatedAt.localeCompare(left.updatedAt))[0];
      if (!latest) return [];
      // 審査を通ったかどうかがこの射影の唯一の分岐。 状態名・QA モード・reviewed head
      // を 1 か所で判定し、 3 つが食い違わないようにする。
      const approved = latest.checkStatus === "test_ok";
      return [{
        repository: repository.repository,
        pullRequestId: latest.id,
        number: latest.number,
        title: latest.title,
        status: testWorkflowStatus(latest.checkStatus),
        checkStatus: latest.checkStatus,
        qaMode: approved ? "approved" : "early",
        headSha: latest.headSha,
        // 審査中は reviewed head を出さない。 出すと先行QAの記録が審査済みの証拠に
        // 化ける。
        reviewedHeadSha: approved ? (latest.reviewedHeadSha ?? null) : null,
        externalVerification: latest.externalVerification ?? null,
        updatedAt: latest.updatedAt,
      }];
    });
  }
}
