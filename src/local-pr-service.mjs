import { access, realpath } from "node:fs/promises";
import { fileURLToPath } from "node:url";
import {
  handleRiskReassessment,
  notifyRiskOnce,
  resetRiskCycleProjection,
} from "./risk-reassessment.mjs";
import { effectiveMergeRisk } from "./merge-risk.mjs";
import { autoMergeDecision, autoMergeRecord } from "./auto-merge.mjs";
import { readSettings } from "./config.mjs";
import { MergeConflictError, StaleReviewError } from "./errors.mjs";
import { withFileLock } from "./file-lock.mjs";
import { serviceLog } from "./service-log.mjs";
import { installPushGuard, pushGuardNeedsInstall } from "./push-guard.mjs";
import { repositoryNotify } from "./local-contracts.mjs";
import { pendingReviewProjection } from "./local-reporter.mjs";
import {
  pullRequestLifecycleMessage,
  pullRequestLifecycleTone,
} from "./pr-lifecycle-notice.mjs";
import { squashMergeLocalPullRequest } from "./local-merge.mjs";
import { syncSourceCheckout } from "./source-checkout-sync.mjs";
import {
  CHECKOUT_SYNC_STATES,
  inspectCheckoutSync,
  sanitizeCheckoutSyncDetail,
} from "./checkout-sync.mjs";
import { mergeFailureMessage, writeMergeFailureLog } from "./merge-failure-log.mjs";
import { prepareMergeRepository } from "./merge-repository.mjs";
import { refreshReviewBase } from "./review-base-refresh.mjs";
import { probeBaseMergeability } from "./submit-probe.mjs";
import {
  approvedPullRequestForManualMerge,
  canBypassPreMergeSystemFailure,
  isHumanOverrideableReviewHold,
} from "./human-decision.mjs";
import { decidePullRequest, decidePullRequests } from "./pr-disposition.mjs";
import {
  isDeferredPublication,
  PUBLICATION_DEFERRED,
  PUBLICATION_PUBLISHED,
} from "./publication-state.mjs";
import { PublicationCoordinator } from "./publication-coordinator.mjs";
import { diffPatchId, inspectLocalPullRequest, git } from "./workspace.mjs";
import { retryReviewScope } from "./retry-review.mjs";
import {
  completedStagesForHead,
  retainedStageProgress,
  retainedStageProjection,
  reviewedHeadShaOf,
} from "./review-stage-progress.mjs";
import { previousReviewSnapshot } from "./previous-review-snapshot.mjs";
import { appendSourceLinks } from "./source-links.mjs";
import {
  assertLocalVersionUnchanged,
  prepareRegisteredVersionFile,
} from "./local-version.mjs";
import { normalizeReviewLane, REVIEW_LANES } from "./review-lane.mjs";
import { decisionSettingsKey, PrListCache } from "./pr-list-cache.mjs";
import { REVIEW_RESTART_REASONS } from "./review-restart-notice.mjs";
import { RefactoringProposalCache } from "./refactoring-proposal-cache.mjs";
import { reviewCheckoutMode } from "./review-checkout.mjs";

const CLI_PATH = fileURLToPath(new URL("./cli.mjs", import.meta.url));

// 同じヘッドに対して自動再審査を許す回数。 1 回目は「審査中にヘッドが動いた」等の
// 正当な取りこぼしを拾うため必要で、それを超えて同じ判定が返るなら再審査では解けない。
const STALE_REQUEUE_LIMIT = 2;

/**
 * `rootPath` は登録元 checkout (head の在処であり autofix の反映先)、
 * `reviewRootPath` は審査の差分起点となる base ref を持つ merge repository。
 * 登録元の base ref は追随前の古い位置に留まりうるので、 差分の起点にはしない
 * (`spec/feature/review-diff-scope.md`)。
 *
 * @implements SPEC-PR-NARRATIVE-RECONCILIATION
 */
function reviewRequest(repository, reviewRepository, pullRequest, options = {}) {
  return {
    localPrId: pullRequest.id,
    repository: repository.repository,
    number: pullRequest.number,
    headSha: pullRequest.headSha,
    headRef: pullRequest.headRef,
    headRepository: repository.repository,
    baseRef: pullRequest.baseRef,
    baseSha: pullRequest.baseSha,
    rootPath: repository.rootPath,
    reviewRootPath: reviewRepository.rootPath,
    testCases: repository.testCases,
    augurBlockTimeoutMs: repository.augurBlockTimeoutMs,
    reviewCheckout: reviewCheckoutMode(repository),
    riskReassessment: options.riskReassessment === true,
    ...(options.riskReassessment === true ? { riskReassessmentContext: {
      score: pullRequest.riskReassessment?.initialScore,
      factors: pullRequest.riskReassessment?.factors ?? [],
      reasons: pullRequest.riskReassessment?.reasons ?? [],
    } } : {}),
    reviewMode: options.reviewMode ?? "full",
    verificationTargets: options.verificationTargets ?? [],
    // どの段階を引き継いだか。 審査結果に載せて外から見えるようにする
    // (`local-reporter.completed`)。
    reusedStages: options.reusedStages ?? [],
    previousReview: options.previousReview ?? null,
    pullRequest: {
      title: pullRequest.title,
      body: pullRequest.body,
      narrative: pullRequest.narrative ?? null,
    },
    reviewedContentUnchanged: options.reviewedContentUnchanged === true,
    reviewLane: normalizeReviewLane(pullRequest.reviewLane),
  };
}

function validationModeSkips(settings) {
  return [
    ...(settings.costValidationSkipReview ? ["reviewer_autofix"] : []),
    ...(settings.costValidationSkipGenius ? ["genius_judgment"] : []),
    ...(settings.costValidationSkipAnatomiaDomain ? ["anatomia_domain_review"] : []),
  ].sort();
}

async function comparablePath(path) {
  return (await realpath(path)).replace(/\\/g, "/").replace(/\/+$/, "").toLowerCase();
}

function sameValidationMode(left, right) {
  return left.length === right.length && left.every((value, index) => value === right[index]);
}

export class LocalPrService {
  constructor({
    store,
    queue,
    jobs = null,
    installGuard = installPushGuard,
    guardNeedsInstall = pushGuardNeedsInstall,
    merge = squashMergeLocalPullRequest,
    prepareMerge = prepareMergeRepository,
    refreshReviewBase: refreshBase = refreshReviewBase,
    probeMergeability = probeBaseMergeability,
    logMergeFailure = writeMergeFailureLog,
    syncCheckout = syncSourceCheckout,
    inspectCheckout = inspectCheckoutSync,
    securityScan,
    publisher,
    prepareVersionFile = prepareRegisteredVersionFile,
    cliPath = CLI_PATH,
    env = process.env,
    loadSettings = () => readSettings(env),
    log = serviceLog,
    notifyLifecycle = null,
    notifyRisk = null,
    notifyReviewRestart = null,
    publicationCoordinator = new PublicationCoordinator(),
  }) {
    if (!store || !queue) {
      throw new TypeError("Local PR service requires a state store and review queue.");
    }
    if (notifyLifecycle !== null && typeof notifyLifecycle !== "function") {
      throw new TypeError("Local PR lifecycle notifier must be a function.");
    }
    this.store = store;
    this.queue = queue;
    this.jobs = jobs ?? queue.jobs ?? null;
    this.installGuard = installGuard;
    this.guardNeedsInstall = guardNeedsInstall;
    this.merge = merge;
    this.prepareMerge = prepareMerge;
    this.refreshReviewBase = refreshBase;
    this.probeMergeability = probeMergeability;
    this.logMergeFailure = logMergeFailure;
    this.syncCheckout = syncCheckout;
    this.inspectCheckout = inspectCheckout;
    this.securityScan = securityScan;
    this.publisher = publisher;
    this.prepareVersionFile = prepareVersionFile;
    this.env = env;
    this.log = log;
    this.cliPath = cliPath;
    this.notifyLifecycle = notifyLifecycle;
    this.notifyRisk = notifyRisk;
    this.notifyReviewRestart = notifyReviewRestart;
    this.publicationCoordinator = publicationCoordinator;
    this.lifecycleLockPath = store.path ? `${store.path}.lifecycle` : null;
    // Read on every decision, not cached: moving the accepted risk threshold has
    // to re-colour and re-sort the dashboard without restarting the service.
    this.loadSettings = loadSettings;
  }

  // 1 周の所要時間はマージ前セキュリティスキャン次第で interval を超える。 前周が
  // まだ走っているうちに次を重ねると、同じ候補を二重に処理しにいく。
  #sweeping = false;
  #listCache = new PrListCache();
  // repositories API が使う未加工の PR 記録。 一覧と同じ版数で使い回し、 呼ぶたびに
  // 全件を SELECT・parse しない (2026-09-11 実測で 1 回約 0.25 秒)。
  #storedListCache = new PrListCache();
  // 一覧の記録は解析結果を持たないので、 提案の根拠 PR だけ 1 件ずつ読む。
  #refactoringProposals = new RefactoringProposalCache(
    (id) => this.store.getPullRequestAnatomia?.(id) ?? null,
  );

  // squash の最中にある PR の id。 マージは数分かかる (マージ前セキュリティスキャン)
  // 一方 closePullRequest は同期で status を書くので、 走っているマージが完了時に
  // status: "merged" を書き戻して取り下げを踏み潰す — 取り下げたはずの変更が board に
  // 出ないまま main へ入る。 審査中の close を拒否するのとまったく同じ理由。
  #merging = new Set();

  async registerRepository(registration) {
    await access(registration.rootPath);
    const topLevel = await git(registration.rootPath, ["rev-parse", "--show-toplevel"]);
    // git prints the long form of the path, while the caller may hold a Windows
    // 8.3 short name (TEMP often holds a `~1` segment): compare where both lead.
    if (await comparablePath(topLevel) !== await comparablePath(registration.rootPath)) {
      throw new Error("root_path must be the root of a Git working tree.");
    }
    await git(registration.rootPath, [
      "rev-parse",
      "--verify",
      `refs/heads/${registration.baseRef}`,
    ]);
    await this.prepareVersionFile(registration.rootPath);
    const guardOptions = {
      repoPath: registration.rootPath,
      cliPath: this.cliPath,
      statePath: this.store.path,
    };
    const hookPath = await this.guardNeedsInstall(guardOptions)
      ? await this.installGuard(guardOptions)
      : await git(registration.rootPath, ["rev-parse", "--git-path", "hooks/pre-push"]);
    return this.store.registerRepository({ ...registration, hookPath });
  }

  async updateRepositoryNotify(repository, notify) {
    const existing = await this.store.getRepository(repository);
    if (!existing) return null;
    return this.store.updateRepositoryNotify(repository, repositoryNotify(notify));
  }

  async listRepositories() {
    return this.#refactoringProposals.project(
      await this.store.listRepositories(),
      await this.#storedPullRequests(),
    );
  }

  // Returned records are shared with later calls. Callers must not mutate them.
  async #storedPullRequests() {
    return this.#storedListCache.read({
      version: await this.store.listVersion?.() ?? null,
      settingsKey: null,
      build: () => this.store.listPullRequests(),
    });
  }

  async getRepository(repository) {
    return this.store.getRepository(repository);
  }

  /** @implements SPEC-DAEMONLESS-PERSISTENT-QUEUE */
  async #reuseSubmittedPullRequest(existing, submission, repository) {
    // 同一 head の再投稿は既存レビューに相乗りする。 その既存 PR がまだ終局して
    // いないのに宛先を持たないと (CLI 投稿の後にセッションが投げ直した等)、
    // 投げ直した側は永久に来ない完了通知を待つことになるので、ここで宛先を
    // 引き継ぐ。 既に宛先がある場合は奪わない (通知は 1 レビュー 1 通)。
    const submissionPatch = (current) => {
      const inFlight = current.checkStatus === "queued" || current.checkStatus === "running";
      if (!inFlight) return null;
      const patch = {};
      if (submission.sessionId && !current.sessionId) patch.sessionId = submission.sessionId;
      const knownSourceUrls = new Set(
        (current.sourceLinks ?? []).map((link) => link.url),
      );
      const newSourceLinks = (submission.sourceLinks ?? []).filter((link) =>
        !knownSourceUrls.has(link.url));
      if (newSourceLinks.length > 0) {
        patch.sourceLinks = [...(current.sourceLinks ?? []), ...newSourceLinks];
        patch.body = appendSourceLinks(current.body, newSourceLinks);
      }
      return patch;
    };
    let reused;
    if (typeof this.store.updatePullRequestWith === "function") {
      reused = await this.store.updatePullRequestWith(existing.id, submissionPatch);
    } else {
      const patch = submissionPatch(existing);
      reused = patch && Object.keys(patch).length > 0
        ? await this.store.updatePullRequest(existing.id, patch)
        : existing;
    }
    // state 作成後・jobId 記録前に提出プロセスが落ちても、再投稿で queue を補修する。
    // enqueue は同じ (repo, number, head) を再利用するので、既存 job があっても二重実行しない。
    const inFlight = reused.checkStatus === "queued" || reused.checkStatus === "running";
    const repaired = inFlight && !reused.jobId
      ? await this.#enqueue(repository, reused)
      : reused;
    if (
      submission.reviewLane === REVIEW_LANES.FAST
      && normalizeReviewLane(repaired.reviewLane) !== REVIEW_LANES.FAST
    ) {
      return this.promotePullRequest(repaired.id, { sessionId: submission.sessionId ?? null });
    }
    return repaired;
  }

  async submitPullRequest(submission) {
    if (submission.reviewLane === REVIEW_LANES.FAST) this.#assertFastLaneAvailable();
    const repository = await this.store.getRepository(submission.repository);
    if (!repository) {
      throw new Error(`Repository '${submission.repository}' is not registered.`);
    }
    const baseRef = submission.baseRef ?? repository.baseRef;
    if (baseRef !== repository.baseRef) {
      throw new Error(
        `Local PR base_ref must match the registered base '${repository.baseRef}'.`,
      );
    }
    const refs = await inspectLocalPullRequest(
      repository.rootPath,
      submission.headRef,
      baseRef,
    );
    await assertLocalVersionUnchanged(repository.rootPath, refs.baseSha, refs.headSha);
    const existing = await this.store.findExactPullRequest(
      repository.repository,
      refs.headSha,
    );
    if (existing) return this.#reuseSubmittedPullRequest(existing, submission, repository);
    // 応答の届かなかった提出の再送が、先の PR のマージ後に届くことがある。同じ head は
    // もう取り込まれているので、新しい PR を作らず (審査も走らせず) マージ済みの PR を返す。
    const merged = typeof this.store.findMergedPullRequestByHead === "function"
      ? await this.store.findMergedPullRequestByHead(repository.repository, refs.headSha)
      : null;
    if (merged) return merged;
    const candidate = {
      repository: repository.repository,
      title: submission.title,
      body: appendSourceLinks(submission.body, submission.sourceLinks),
      sourceLinks: submission.sourceLinks ?? [],
      author: submission.author,
      draft: false,
      labels: submission.labels ?? [],
      assignees: submission.assignees ?? [],
      reviewers: submission.reviewers ?? [],
      headRef: submission.headRef,
      baseRef,
      headSha: refs.headSha,
      baseSha: refs.baseSha,
      sessionId: submission.sessionId ?? null,
      reviewLane: normalizeReviewLane(submission.reviewLane),
    };
    const creation = typeof this.store.createPullRequestIfAbsent === "function"
      ? await this.store.createPullRequestIfAbsent(candidate)
      : { pullRequest: await this.store.createPullRequest(candidate), created: true };
    if (!creation.created) {
      return this.#reuseSubmittedPullRequest(creation.pullRequest, submission, repository);
    }
    const pullRequest = creation.pullRequest;
    await this.#announceLifecycle("created", pullRequest);
    // 載らない head を審査へ通すと、モデルレビューもテストも走らせた末に取り込みで
    // 落ちる。 判定は取り込みとまったく同じ手順で行い、 結果は捨てる (載せ替えの本番は
    // 取り込み時)。
    const probe = await this.#probeBaseMergeability(repository, pullRequest);
    if (probe?.status === "conflict") {
      return this.store.updatePullRequest(pullRequest.id, {
        checkStatus: "action_required",
        reasons: [probe.reason],
      });
    }
    return this.#enqueue(repository, pullRequest);
  }

  /**
   * 提出時の早期チェック。 判定できなかった場合は審査へ進める — 取り込み時に改めて
   * 判定されるので、 ここで止めると判定器の不調が提出そのものを塞いでしまう。
   */
  async #probeBaseMergeability(repository, pullRequest) {
    if (typeof this.probeMergeability !== "function") return null;
    try {
      const mergeRepository = await this.prepareMerge({
        repository,
        pullRequest,
        statePath: this.store.path,
      });
      return await this.probeMergeability({
        mergeRepository,
        baseRef: pullRequest.baseRef,
        headSha: pullRequest.headSha,
      });
    } catch {
      return null;
    }
  }

  /**
   * `force` は「審査中でも投げ直す」ための人手の escape hatch。
   *
   * 進行中の審査が止まっても、 保持プロセス (コーディネータ) は生きているので
   * `reclaimAbandoned` が拾わず、 job が無いことを条件にする
   * `recoverInterruptedReviews` も対象にしない。 通常の retry / close も
   * 「審査中」ガードに弾かれ、 Revisor を落とす以外の回復手段が無くなる。
   * force はその止まった job を理由付きで終局させてから投げ直す。
   *
   * @implements SPEC-MANUAL-STALLED-REVIEW-RECOVERY
   */
  async retryPullRequest(id, { fastLane = false, force = false, noticeSessionId = null } = {}) {
    const pullRequest = await this.store.getPullRequest(id);
    if (!pullRequest) throw new Error(`Local PR '${id}' was not found.`);
    if (pullRequest.status !== "open") {
      throw new Error("Only an open local PR can be reviewed again.");
    }
    if (typeof fastLane !== "boolean") throw new Error("fast_lane must be a boolean.");
    if (typeof force !== "boolean") throw new Error("force must be a boolean.");
    if (fastLane) this.#assertFastLaneAvailable();
    if (force) await this.#abandonStalledReview(pullRequest);
    return this.#requeue(pullRequest, {
      reviewLane: fastLane ? REVIEW_LANES.FAST : REVIEW_LANES.STANDARD,
      allowActiveSameHead: force,
      noticeSessionId,
      reason: REVIEW_RESTART_REASONS.MANUAL,
    });
  }

  /** @implements SPEC-REVIEW-FAST-LANE-AUTHORITY */
  async promotePullRequest(id, { sessionId = null } = {}) {
    const pullRequest = await this.store.getPullRequest(id);
    if (!pullRequest) throw new Error(`Local PR '${id}' was not found.`);
    if (pullRequest.status !== "open" || pullRequest.checkStatus !== "queued") {
      throw new Error("Only a queued open local PR can be moved to the fast lane.");
    }
    if (sessionId && pullRequest.sessionId && sessionId !== pullRequest.sessionId) {
      throw new Error("Only the submitting Concordia session can promote this local PR.");
    }
    if (normalizeReviewLane(pullRequest.reviewLane) === REVIEW_LANES.FAST) {
      return pullRequest;
    }
    this.#assertFastLaneAvailable();
    await this.queue.promote(id);
    return this.store.updatePullRequest(id, {
      reviewLane: REVIEW_LANES.FAST,
      fastLanePromotedAt: new Date().toISOString(),
      fastLaneRequestedBySessionId: sessionId,
    });
  }

  /**
   * 取り下げる。 マージせずに終わる PR (別経路で main へ入った / 案を破棄した) を
   * 終局させ、 board と test workflow から外す。
   *
   * 審査中とマージ中は拒否する。 どちらも走っている処理が完了時に自分の結果を
   * 書き戻すので、 先に closed にしても上書きされる — 審査なら open へ戻ったように
   * 見えるだけ、 マージなら取り下げたはずの変更がそのまま main へ入る。
   * 理由は必須。空白を trim した後の文字列を記録し、後から取り下げの判断を辿れるようにする。
   */
  async closePullRequest(id, { reason = null } = {}) {
    // 取り下げは変更を main へ入れないまま board から消す。 理由が無いと、後から見た
    // 人には「直し切れなかったのか、要らなくなったのか、既に入っているのか」が判別
    // できず、同じ変更が作り直される。 バイパスマージが --reason を要求するのと同じ
    // 理由で、取り下げにも必ず理由を残させる。
    const closeReason = typeof reason === "string" ? reason.trim() : "";
    if (!closeReason) {
      throw new Error("Closing a local PR requires a reason (it is what makes the withdrawal reviewable).");
    }
    // 同一プロセスの async merge が lock を持っているとき、 その PR の取り下げを
    // merge の終わりまで待たせない。既存の in-memory guard で即座に拒否する。
    if (this.#merging.has(id)) {
      throw new Error("A local PR being merged cannot be closed; wait for the merge to finish.");
    }
    const close = async () => {
      const pullRequest = await this.store.getPullRequest(id);
      if (!pullRequest) throw new Error(`Local PR '${id}' was not found.`);
      if (pullRequest.status !== "open") {
        throw new Error(`Only an open local PR can be closed (it is '${pullRequest.status}').`);
      }
      if (pullRequest.checkStatus === "queued" || pullRequest.checkStatus === "running") {
        throw new Error("A local PR under review cannot be closed; wait for the review to finish.");
      }
      return this.store.updatePullRequest(id, {
        status: "closed",
        closedAt: new Date().toISOString(),
        closeReason,
      });
    };
    const closed = this.lifecycleLockPath
      ? await withFileLock(this.lifecycleLockPath, close, { label: "close-pull-request" })
      : await close();
    await this.#announceLifecycle("closed", closed);
    return closed;
  }

  /**
   * プロセス再起動で失われたレビューを拾い直す。
   *
   * 永続ジョブが `queued` / `running` なら、その PR は既にキューまたはワーカーに属するため
   * 再投入してはいけない。反対に、実行中の job が無いこの 2 状態は「中断された」ことの
   * 証明になる。時間しきい値は不要で、復旧しないと
   * `queue.submit` の再投入ガード (`queued` / `running` は force 無しで弾く) により
   * 永久に動かないゾンビとして残り続ける。
   *
   * 1 件の失敗で起動全体を落とさない。 復旧できない PR は理由付きで `failed` にして、
   * 人間が retry / 取り下げを判断できる状態にする。
   */
  async recoverInterruptedReviews() {
    const interrupted = [];
    for (const pullRequest of await this.store.listPullRequests()) {
      if (
        pullRequest.status === "open"
        && (pullRequest.checkStatus === "running" || pullRequest.checkStatus === "queued")
        && !await this.#hasActiveReviewJob(pullRequest.id, { unknownIsActive: false })
      ) interrupted.push(pullRequest);
    }

    const recovered = [];
    const failed = [];
    for (const candidate of interrupted) {
      // 一覧の記録は解析結果を持たない。 再投入は引き継ぐ段階の成果を読むので全体を読む。
      const pullRequest = await this.store.getPullRequest(candidate.id) ?? candidate;
      try {
        // 復旧失敗の通知はここが唯一の担当。 #enqueue に送らせると、直後に上書き
        // する enqueue 側の理由で 1 通出てから復旧理由でもう 1 通出てしまう。
        await this.#requeue(pullRequest, {
          announceFailure: false,
          allowActiveSameHead: true,
          reason: REVIEW_RESTART_REASONS.INTERRUPTED,
        });
        recovered.push({ id: pullRequest.id, repository: pullRequest.repository, number: pullRequest.number });
      } catch (error) {
        const reason = error instanceof Error ? error.message : String(error);
        // #requeue が enqueue 前に落ちた場合 (repo 未登録 / ブランチ消失) は
        // まだ `running` のままなので、ここで必ず終端状態へ落とす。
        const record = await this.store.updatePullRequest(pullRequest.id, {
          checkStatus: "failed",
          error: `Revisor restarted while this review was in flight and it could not be resumed: ${reason}`,
        });
        await this.#announceLifecycle("review_failed", record);
        failed.push({ id: pullRequest.id, repository: pullRequest.repository, number: pullRequest.number, reason });
      }
    }
    return { scanned: interrupted.length, recovered, failed };
  }

  /**
   * 審査済みヘッドと現在ヘッドが「同じ内容」か。
   *
   * base が動くたびに載せ替えが要る運用では、 SHA 一致を条件にすると再提出のたびに
   * 全段階をやり直すことになる。 モデルレビューが最も高いので、 内容が変わっていない
   * 載せ替えでそれを払い直すのは無駄。 判定は merge-base からの差分の指紋
   * (`git patch-id --stable`) で、 SHA だけ変わったヘッドを同一内容として扱う。
   *
   * 比較できない場合 (審査済み SHA が GC された等) は false を返す。 未知の内容を
   * 「審査済み」と見なす側に倒さない。
   */
  async #reviewedContentUnchanged(repository, pullRequest, refs) {
    // 完走したレビューは `reviewedHeadSha` を残すが、途中で落ちたレビューでは
    // 段階チェックポイントしか残らない。 どちらの場合も同じ入口から読む。
    const reviewed = reviewedHeadShaOf(pullRequest);
    if (typeof reviewed !== "string" || !reviewed) return false;
    if (reviewed.toLowerCase() === refs.headSha.toLowerCase()) return true;
    try {
      const [reviewedPatchId, currentPatchId] = await Promise.all([
        diffPatchId(repository.rootPath, reviewed, refs.baseSha),
        diffPatchId(repository.rootPath, refs.headSha, refs.baseSha),
      ]);
      return Boolean(reviewedPatchId) && reviewedPatchId === currentPatchId;
    } catch {
      return false;
    }
  }

  /**
   * 同一ヘッドに対する自動再審査の回数を数え、上限内なら 1 回分を確保する。
   *
   * ヘッドが動いた再審査は正当な作業 (autofix コミット等) なので数え直す。
   * 数えるのは「同じヘッドのまま stale が返り続ける」場合だけ。
   */
  async #admitStaleRequeue(id, headSha) {
    const key = headSha ? String(headSha).toLowerCase() : "unknown";
    const record = await this.store.getPullRequest(id);
    const previous = record?.staleReviewRequeue ?? null;
    const count = previous && previous.headSha === key ? previous.count : 0;
    if (count >= STALE_REQUEUE_LIMIT) return false;
    await this.store.updatePullRequest(id, {
      staleReviewRequeue: { headSha: key, count: count + 1 },
    });
    return true;
  }

  async #requeue(pullRequest, {
    announceFailure = true,
    forceFullReview = false,
    noticeSessionId = null,
    allowActiveSameHead = false,
    reviewLane = normalizeReviewLane(pullRequest.reviewLane),
    reason = forceFullReview ? REVIEW_RESTART_REASONS.RISK_REASSESSMENT : REVIEW_RESTART_REASONS.STALE_CONTENT,
  } = {}) {
    const repository = await this.store.getRepository(pullRequest.repository);
    if (!repository) {
      throw new Error(`Repository '${pullRequest.repository}' is not registered.`);
    }
    // The branch may have moved since the failed run, so re-resolve both refs.
    const refs = await inspectLocalPullRequest(
      repository.rootPath,
      pullRequest.headRef,
      pullRequest.baseRef,
    );
    const active = pullRequest.checkStatus === "queued" || pullRequest.checkStatus === "running";
    if (
      !allowActiveSameHead
      && active
      && refs.headSha === pullRequest.headSha
      && await this.#hasActiveReviewJob(pullRequest.id)
    ) {
      throw new Error(
        "A local PR under review cannot be re-queued at the same head; wait for it to finish.",
      );
    }
    await assertLocalVersionUnchanged(repository.rootPath, refs.baseSha, refs.headSha);
    // 内容一致は patch-id で見た事実であって、 引き継ぎ判断の結果ではない。
    // 衝突解消の引き継ぎ (`merge_conflict_resolution`) はモデルレビューだけを飛ばす話で、
    // 差分内容は実際に変わっている。 ここで true に倒すと runner が前回の
    // runtimeVerification をそのまま流用し、 変わった内容に対する「人間の動作確認が必要」が
    // 消える (merge-risk / pr-disposition のマージ阻止要因)。 事実のまま渡す。
    const reviewedContentUnchanged = await this.#reviewedContentUnchanged(repository, pullRequest, refs);
    let scope = retryReviewScope(pullRequest, refs.headSha, { reviewedContentUnchanged });
    const previousValidationMode = [...(pullRequest.reviewPlan?.validationMode?.skipped ?? [])].sort();
    const currentValidationMode = pullRequest.reviewPlan
      ? validationModeSkips(this.loadSettings())
      : [];
    if (pullRequest.reviewPlan && !sameValidationMode(previousValidationMode, currentValidationMode)) {
      // 設定が変わったら古い通過は使い回さない。 段階フラグごと捨てる。
      scope = { reviewMode: "full", verificationTargets: [] };
    }
    if (forceFullReview) scope = { reviewMode: "full", verificationTargets: [], riskReassessment: true };
    // 前回の審査は再検証が読む項目だけを写す。 審査キューは写しを request に埋めず、
    // 参照と別の表に分けて持つ (`job-previous-review.mjs`)。
    const previousReview = scope.reviewMode === "verification"
      ? previousReviewSnapshot(pullRequest)
      : null;
    const reusedStages = scope.reusedStages ?? [];
    const requeued = await this.#enqueue(
      repository,
      await this.store.updatePullRequest(pullRequest.id, {
        ...pendingReviewProjection(),
        ...(noticeSessionId ? { noticeSessionId } : {}),
        // 引き継ぐ段階の通過と成果だけは捨てずに残す。 これが無いと、次に落ちた
        // ときにまた最初からになるうえ、再検証が前回結果を読めない。
        ...retainedStageProjection(pullRequest, reusedStages),
        reviewStages: retainedStageProgress(pullRequest, reusedStages, refs.headSha),
        reusedStages,
        headSha: refs.headSha,
        baseSha: refs.baseSha,
        checkStatus: "queued",
        error: null,
        // A publication failure is a blocker until it is superseded. A fresh
        // review is that supersession, so keeping the old merge error would
        // leave the re-approved PR permanently un-mergeable on the board.
        mergeError: null,
        reviewLane: normalizeReviewLane(reviewLane),
        // 人が求めた再審査 (作成者の出し直し・手動 retry) は新しい審査の起点。 前の head で
        // 付いた高スコアの保留を引き継ぐと、閾値内で通っても自動マージが止まり続ける。
        ...(reason === REVIEW_RESTART_REASONS.MANUAL ? resetRiskCycleProjection() : {}),
      }),
      // The refs may be unchanged, and the queue caches settled jobs by exact
      // head, so an unforced re-review would resolve to the run being retried.
      { force: true },
      { announceFailure, requestOptions: { ...scope, previousReview, reviewedContentUnchanged } },
    );
    // Queue admission can fail after the PR projection is prepared. Announce
    // reuse only once a worker can actually consume the retained evidence.
    await this.#announceStageReuse(pullRequest, reusedStages, scope);
    await this.#announceReviewRestart(requeued, reason);
    return requeued;
  }

  /**
   * 再審査の開始を知らせる。 再審査はどの経路 (人手の retry・再起動後の復旧・審査後の
   * 内容変化・高スコアの自動修正) でも {@link #requeue} を通るので、 ここが唯一の通知点。
   * 板・Discord の lifecycle と、 PR を出したセッションへの通知の両方を出す。
   * 通知は best-effort で、 失敗しても再審査の受付は変えない。
   *
   * @implements SPEC-REVIEW-RESTART-NOTICE
   */
  async #announceReviewRestart(pullRequest, reason) {
    await this.#announceLifecycle("review_queued", pullRequest);
    if (!this.notifyReviewRestart) return;
    try {
      await this.notifyReviewRestart(pullRequest, reason);
    } catch {
      // Session notification is observability only; it must not change PR admission.
    }
  }

  /**
   * 引き継いだ段階を PR のタイムラインへ残す。
   *
   * 黙って飛ばすと、通っていない段階が通ったように見える事故になる。 何を、どの
   * ヘッドの通過として引き継いだのかを、再投入の時点で読める場所に書く。
   */
  async #announceStageReuse(pullRequest, reusedStages, scope) {
    if (reusedStages.length === 0) return;
    if (typeof this.store.appendPullRequestEvent !== "function") return;
    const matchedBy = {
      diff_content: "差分の内容一致",
      merge_conflict_resolution: "マージ衝突解消後の引き継ぎ",
      head_sha: "head SHA 一致",
    }[scope.reusedReview?.matchedBy] ?? "記録済み段階";
    await this.store.appendPullRequestEvent(pullRequest.id, {
      event: "review_stage_reuse",
      message: `通過済みの審査段階を引き継ぎます (${reusedStages.join(", ")}): ${matchedBy}。`
        + ` 再実行: ${scope.verificationTargets.join(", ") || "なし"}`,
      tone: "idle",
    });
  }

  /**
   * 止まった審査 job を終局させる。 終局させずに再投入すると、 同じ PR に対して
   * running のままの古い job と新しい job が並び、 `#hasActiveReviewJob` から見た
   * 「審査中」が二度と解けなくなる。
   *
   * @implements SPEC-MANUAL-STALLED-REVIEW-RECOVERY
   */
  async #abandonStalledReview(pullRequest) {
    if (!this.jobs || typeof this.jobs.abandonForLocalPr !== "function") {
      throw new Error("A forced retry requires the durable review job store.");
    }
    const reason = "The review was force-retried while it was still marked running;"
      + " Revisor abandoned the stalled job.";
    // Revoke ownership before touching the durable job. A worker that wakes up
    // during this operation must not project its late result or trigger auto-merge.
    await this.store.updatePullRequest(pullRequest.id, {
      jobId: null,
      checkStatus: "failed",
      error: reason,
    });
    return this.jobs.abandonForLocalPr(pullRequest.id, reason);
  }

  /**
   * その PR にもう意味の無い審査 job を理由付きで終局させる。
   *
   * 旧来の queue 実装は job を持たないので、 その場合は何もしない (機能は落とすが
   * 黙って別物に化けさせない)。
   *
   * @implements SPEC-MANUAL-STALLED-REVIEW-RECOVERY
   */
  async #settleObsoleteReviewJobs(pullRequest, reason) {
    if (!this.jobs || typeof this.jobs.abandonForLocalPr !== "function") return [];
    return this.jobs.abandonForLocalPr(pullRequest.id, reason);
  }

  async #hasActiveReviewJob(pullRequestId, { unknownIsActive = true } = {}) {
    // 永続ジョブが無い queued / running は、ワーカー死亡後の古い PR 状態でしかない。
    // jobs が渡されない旧来の queue 実装では安全側に倒して従来の再投入拒否を維持する。
    if (!this.jobs || typeof this.jobs.list !== "function") return unknownIsActive;
    return (await this.jobs.list()).some((job) =>
      (job.localPrId ?? job.request?.localPrId) === pullRequestId
      && (job.status === "queued" || job.status === "running"));
  }

  async #enqueue(repository, pullRequest, options, {
    announceFailure = true,
    requestOptions = {},
  } = {}) {
    try {
      // 審査の差分起点は、実際に squash 先となる merge repository の base ref から読む。
      // 登録元 checkout はマージのたびには追随しないので、 そちらを起点にすると他 PR が
      // マージしたぶんまでこの PR の変更として審査へ渡る (`review-diff-scope.md`)。
      const reviewRepository = await this.prepareMerge({
        repository,
        pullRequest,
        statePath: this.store.path,
      });
      // 別拠点が GitHub へ publish したぶんを取り込んでから差分を取る。 取り込めなくても
      // 審査は止めない (`review-base-refresh.mjs`)。
      await this.refreshReviewBase({
        repository: reviewRepository,
        baseRef: pullRequest.baseRef,
        env: this.env,
        log: this.log,
      });
      await this.queue.submit(
        reviewRequest(repository, reviewRepository, pullRequest, requestOptions),
        options,
      );
    } catch (error) {
      const failed = await this.store.updatePullRequest(pullRequest.id, {
        checkStatus: "failed",
        error: error instanceof Error ? error.message : String(error),
      });
      if (announceFailure) await this.#announceLifecycle("review_failed", failed);
      throw error;
    }
    return this.store.getPullRequest(pullRequest.id);
  }

  /**
   * マージ後、 登録 checkout に実際入ったかを見て PR へ記録する。
   *
   * **マージは既に成立し公開も済んでいる**ので、 ここで失敗にはしない。 記録するのは
   * 「入っていない」という事実と理由だけで、 直すのは人の判断 (汚れた worktree を
   * 捨てるか、 履歴をどうするか)。
   *
   * 記録しないと `merged` / `mergeError: null` のまま未反映が残り、 提出した側からは
   * 成功にしか見えず、古い base のまま次の作業が始まる。
   */
  async #recordCheckoutSync({ pullRequest, repository, mergeCommitSha, syncReason }) {
    let inspection;
    try {
      inspection = await this.inspectCheckout({
        repoPath: repository.rootPath,
        baseRef: pullRequest.baseRef,
        mergeCommitSha,
      });
    } catch (error) {
      // 判定できないこと自体はマージの失敗ではない。 判定不能として残す。
      inspection = {
        state: "unknown",
        detail: sanitizeCheckoutSyncDetail(error),
        baseSha: null,
      };
    }

    const state = CHECKOUT_SYNC_STATES.includes(inspection?.state)
      ? inspection.state
      : "unknown";
    if (state === "in_sync") {
      return pullRequest;
    }

    const checkoutSync = {
      state,
      detail: sanitizeCheckoutSyncDetail(inspection?.detail),
      baseRef: pullRequest.baseRef,
      baseSha: inspection?.baseSha ?? null,
      mergeCommitSha,
      syncReason: syncReason ? sanitizeCheckoutSyncDetail(syncReason) : null,
      checkedAt: new Date().toISOString(),
    };
    try {
      this.log("merge_checkout_not_synced", {
        localPrId: pullRequest.id,
        repository: pullRequest.repository,
        number: pullRequest.number,
        state,
        baseRef: pullRequest.baseRef,
      }, { level: "warn" });
    } catch {
      // ログは観測用。 記録そのものを止めない。
    }
    return this.store.updatePullRequest(pullRequest.id, { checkoutSync });
  }
  async #announceLifecycle(event, pullRequest) {
    if (typeof this.store.appendPullRequestEvent === "function") {
      await this.store.appendPullRequestEvent(pullRequest.id, {
        event,
        message: pullRequestLifecycleMessage(event, pullRequest),
        tone: pullRequestLifecycleTone(event),
      });
    }
    if (!this.notifyLifecycle) return;
    try {
      await this.notifyLifecycle(event, pullRequest);
    } catch {
      // Discord status is observability only; it must not change PR admission.
    }
  }

  async getPullRequest(id) {
    const pullRequest = await this.store.getPullRequest(id);
    return pullRequest ? decidePullRequest(pullRequest, this.loadSettings()) : null;
  }

  async getRepository(repository) {
    return this.store.getRepository(repository);
  }

  async recordExternalVerification(id, verification) {
    const pullRequest = await this.store.getPullRequest(id);
    if (!pullRequest) {
      const error = new Error("Local PR was not found.");
      error.status = 404;
      error.body = {
        error: {
          code: "not_found",
          message: error.message,
        },
      };
      throw error;
    }
    const record = (current) => {
      if (current.status !== "open") {
        const error = new Error("External verification can only be recorded for an open local PR.");
        error.status = 409;
        error.body = { error: error.message, status: current.status };
        throw error;
      }
      if (verification.headSha !== current.headSha) {
        const error = new Error("External verification head SHA does not match the local PR.");
        error.status = 409;
        error.body = { error: error.message, headSha: current.headSha };
        throw error;
      }
      return {
        externalVerification: { ...verification, recordedAt: new Date().toISOString() },
      };
    };
    // Status and head are checked inside the write transaction, not against the
    // record read above: a daemon-less retry or close can move either from
    // another process between the lookup and the write.
    const recorded = await this.store.updatePullRequestWith(id, record);
    return decidePullRequest(recorded, this.loadSettings());
  }

  // Board order is derived from current mergeability and creation time. Keeping
  // it at read time makes a just-approved PR move immediately without rewriting
  // stored records.
  async listPullRequests() {
    const settings = this.loadSettings();
    // Read the version before records so a concurrent write cannot pair a fresh token with old data.
    const version = await this.store.listVersion?.() ?? null;
    return this.#listCache.read({
      version,
      settingsKey: decisionSettingsKey(settings),
      build: async () => decidePullRequests(await this.store.listPullRequests(), settings),
    });
  }

  async testWorkflowProducts() {
    return this.store.testWorkflowProducts();
  }

  /** 一覧の `include=reviewReport` 用。 一覧の記録は本文を持たないので別に読む。 */
  async readReviewReports(ids) {
    return await this.store.readReviewReports?.(ids) ?? new Map();
  }

  // squash マージは base ref を前進させる。定期スイープ・レビュー完了時の自動マージ・
  // UI からの手動マージ・Releases タブの即時公開を publicationCoordinator が直列化し、
  // 同じ baseSha / version を同時に選ばせない。
  // `humanApproved` はボードの明示操作かどうか。 既定を true にしているのは、
  // 呼び出し元が HTTP の merge エンドポイント (token / セッション必須) だから。
  // 自動マージ経路だけが false を渡し、 Genius の判断保留を勝手に解けなくする。
  /**
   * `bypass` は CLI 限定のバイパスマージ。 Revisor / Concordia 自身が落ちて審査を回せない
   * ときに、まず動作を取り戻すための最小経路で、理由の記録を必須にしている
   * (復旧後に後追いレビューする対象を、記録から必ず特定できるようにするため)。
   * HTTP 経路はこの引数を渡さない。
   */
  async mergePullRequest(id, { humanApproved = true, bypass = null, deferPush = false } = {}) {
    if (bypass && !String(bypass.reason ?? "").trim()) {
      throw new Error("A bypass merge requires a reason.");
    }
    return this.publicationCoordinator.run(() => this.lifecycleLockPath
      ? withFileLock(
        this.lifecycleLockPath,
        () => this.#mergeOnce(id, humanApproved, bypass, deferPush),
        { label: "merge-pull-request" },
      )
      : this.#mergeOnce(id, humanApproved, bypass, deferPush));
  }

  /** @implements SPEC-MANUAL-STALLED-REVIEW-RECOVERY */
  async #mergeOnce(id, humanApproved, bypass = null, deferPush = false) {
    const pullRequest = await this.store.getPullRequest(id);
    if (!pullRequest) throw new Error(`Local PR '${id}' was not found.`);
    // 終局済み (merged / closed) を再びマージしない。 closed を通すと、 取り下げた
    // 変更が board に出ないまま main へ入る。
    if (pullRequest.status !== "open") {
      throw new Error(`Only an open local PR can be merged (it is '${pullRequest.status}').`);
    }
    const repository = await this.store.getRepository(pullRequest.repository);
    if (!repository) {
      throw new Error(`Repository '${pullRequest.repository}' is not registered.`);
    }
    // 取り下げを締め出す区間は、 squash を始めてから status を書き終えるまで。
    // base ref が動いたあとに close が通ると、 main へ入った変更が closed として
    // board から消え、 記録と Git が食い違う。
    this.#merging.add(id);
    let mergeRootPath = null;
    try {
      // The merge endpoint is the board's explicit human action. Genius reviews
      // stay action_required for auto-merge, but the sole card-confirmation hold
      // may be acknowledged here without weakening any other blocker.
      const approvedPullRequest = humanApproved
        ? approvedPullRequestForManualMerge(pullRequest)
        : pullRequest;
      const allowSystemFailureOverride = humanApproved
        && (isHumanOverrideableReviewHold(pullRequest)
          || canBypassPreMergeSystemFailure(pullRequest));
      const mergeRepository = await this.prepareMerge({
        repository,
        pullRequest: approvedPullRequest,
        statePath: this.store.path,
      });
      mergeRootPath = mergeRepository.rootPath;
      const publication = await this.merge({
        repository: mergeRepository,
        pullRequest: approvedPullRequest,
        env: this.env,
        allowSystemFailureOverride,
        ...(!humanApproved && !bypass ? { autoMerge: true } : {}),
        ...(deferPush ? { deferPush: true } : {}),
        ...(bypass ? { bypass } : {}),
        ...(this.securityScan ? { scan: this.securityScan } : {}),
        ...(this.publisher ? { publish: this.publisher } : {}),
      });
      const mergeCommitSha = typeof publication === "string"
        ? publication
        : publication.mergeCommitSha;
      // GitHub へ届いたか保留したかは記録の上で区別する。 保留のままの PR を
      // `publishedAt` 付きで残すと、 後送 (`revisor publish-pending`) の対象が
      // 記録から辿れなくなる。
      const deferred = isDeferredPublication(publication);
      const merged = await this.store.updatePullRequest(id, {
        status: "merged",
        checkStatus: "test_ok",
        // A bypass merge can terminate the PR while its review worker is still
        // alive. Revoke that worker's reporter ownership before settling its job.
        jobId: null,
        reasons: [],
        mergeCommitSha,
        mergeError: null,
        releaseTag: typeof publication === "object" ? publication.releaseTag ?? null : null,
        releaseUrl: typeof publication === "object" ? publication.releaseUrl ?? null : null,
        publication: deferred ? PUBLICATION_DEFERRED : PUBLICATION_PUBLISHED,
        deferredPublishReason: deferred ? publication.deferredReason ?? null : null,
        publishedAt: deferred ? null : new Date().toISOString(),
        mergedAt: new Date().toISOString(),
        // 審査を通さずに入った変更は、記録の上で通常のマージと区別できなければならない。
        // 後追いレビューの対象一覧はこの印から作る。
        ...(bypass
          ? {
            bypassMerge: {
              reason: String(bypass.reason).trim(),
              actor: bypass.actor ?? "cli",
              checkStatusAtMerge: pullRequest.checkStatus,
              reviewedHeadSha: pullRequest.reviewedHeadSha ?? null,
              at: new Date().toISOString(),
              reviewedAfterRecovery: false,
            },
          }
          : {}),
      });
      // マージで PR は終局したが、 走っていた審査 job は誰も終局させないので running の
      // まま残る (実例: bypass マージ後も Concordia#1269 の job が running のままだった)。
      // 残すと `#hasActiveReviewJob` が永久に真になり、 同じ PR の再投入経路が閉じる。
      try {
        await this.#settleObsoleteReviewJobs(
          merged,
          "The local PR was merged; Revisor settled the review job that was still in flight.",
        );
      } catch (error) {
        // The merge and its terminal PR record are already committed. Queue
        // cleanup is diagnostic maintenance and cannot turn that success into a
        // reported merge failure; retain a redacted breadcrumb for repair.
        try {
          this.log("review_job_settlement_failed", {
            localPrId: merged.id,
            repository: merged.repository,
            error: error instanceof Error ? error.message : String(error),
          }, { level: "warn" });
        } catch {
          // The injected logger is observability only; merge state is already terminal.
        }
      }
      // 隔離 checkout でマージしたので、登録元フォルダの base は取り残される。
      // 次の PR が「main と競合」になる前に、安全に ff できるときだけ追随させる。
      // 同期できなくてもマージは成立しているので、理由を残して先へ進む。
      const sync = await this.syncCheckout({
        sourceRootPath: repository.rootPath,
        mergeRootPath,
        baseRef: pullRequest.baseRef,
      });
      if (!sync.synced) {
        process.stderr.write(
          `Revisor did not fast-forward ${repository.repository} ${pullRequest.baseRef}`
          + ` in ${repository.rootPath}: ${sync.reason}\n`,
        );
      }
      // sync の自己申告ではなく、 **登録 checkout の base が実際にマージを含むか**を見る。
      // `already up to date` のように synced=false でも同期している場合があり、 逆に
      // 成功と報告しても入っていない場合がある。
      const settled = await this.#recordCheckoutSync({
        pullRequest: merged,
        repository,
        mergeCommitSha,
        syncReason: sync.synced ? null : sync.reason,
      });
      await this.#announceLifecycle(bypass ? "bypass_merged" : "merged", settled);
      if (effectiveMergeRisk(pullRequest)?.score >= 60) {
        try { await notifyRiskOnce({ store: this.store, id, event: "merged", notify: this.notifyRisk }); }
        catch {
          // Publication has completed. A notification-store failure must not relabel it as failed.
          this.log("risk_notice_unrecorded", { localPrId: id, event: "merged" }, { level: "warn" });
        }
      }
      return settled;
    } catch (error) {
      try {
        this.logMergeFailure({
          error,
          repository,
          pullRequest,
          mergeRootPath,
        });
      } catch {
        // Observability failure must not replace the merge failure returned to
        // the caller or prevent its safe, redacted board projection.
      }
      // コンフリクトは再審査では直らない: ブランチ側の rebase が要るので、 Test OK
      // から外して人間の判断待ちに落とす (Test Forum からも消える)。
      if (error instanceof MergeConflictError) {
        const reviewedHeadSha = reviewedHeadShaOf(pullRequest);
        const reviewCompleted = completedStagesForHead(pullRequest, {
          headSha: reviewedHeadSha,
        }).has("review");
        await this.store.updatePullRequest(id, {
          checkStatus: "action_required",
          reasons: [error.message],
          // 審査は通っている。 衝突解消で head が変わっても次の審査はモデルレビューを
          // 飛ばせるよう、 どの審査結果を引き継いでよいかを残す (retry-review.mjs)。
          ...(reviewCompleted && reviewedHeadSha
            ? {
                mergeConflictAfterReview: {
                  reviewedHeadSha,
                  conflictedPaths: error.conflictedPaths ?? [],
                  at: new Date().toISOString(),
                },
              }
            : {}),
        });
        throw error;
      }
      // 審査後に差分内容が変わったヘッドは、新しい内容をそのまま再審査に回す。
      // ただし同じヘッドで何度も stale 判定が返るのは、再審査では解けない事態
      // (審査済み SHA の消失など) が起きている証拠なので、そこで自動再投入を打ち切って
      // 人間の判断へ渡す。 60 秒周期のスイープが同じ再審査を無限に積み続けるのを防ぐ。
      if (error instanceof StaleReviewError) {
        // Built-in merge checks attach the resolved current head to the error.
        // Keep injected or legacy merge implementations on the same per-head
        // policy: they may still throw the older, message-only error shape.
        // `pullRequest` is the record admitted to this merge attempt, so it is
        // the safe fallback rather than sharing a global "unknown" counter.
        if (!await this.#admitStaleRequeue(id, error.headSha ?? pullRequest.headSha)) {
          const held = await this.store.updatePullRequest(id, {
            checkStatus: "action_required",
            reasons: [
              `${error.message} 同じヘッドで再審査を ${STALE_REQUEUE_LIMIT} 回試しても解消しないため、`
              + "自動再審査を停止しました。",
            ],
          });
          await this.#announceLifecycle("review_failed", held);
          throw error;
        }
        await this.#requeue(pullRequest);
        throw error;
      }
      // A publication failure carries Git and GitHub API text straight onto the
      // decision board and into notifications, so it obeys the same boundary as
      // any other stored free-form output: locations survive, secrets do not.
      await this.store.updatePullRequest(id, {
        mergeError: mergeFailureMessage(error),
      });
      throw error;
    } finally {
      this.#merging.delete(id);
    }
  }

  // レビュー完了直後の 1 回だけでは「その時点で base が古かった」PR が永久に残る。
  // base が進んでも squash が通るようになった PR を拾う定期スイープ。 見送りは
  // 記録しない (毎周期 autoMerge 記録を書き換えると updatedAt が無意味に churn する)。
  async sweepAutoMerge() {
    const summary = { attempted: 0, merged: 0, failed: 0 };
    if (this.#sweeping) return summary;
    this.#sweeping = true;
    try {
      const settings = this.loadSettings();
      if (!settings.autoMergeEnabled) return summary;
      const candidates = (await this.store.listPullRequests()).filter((pullRequest) =>
        pullRequest.status === "open"
        && pullRequest.checkStatus === "test_ok");
      for (const candidate of candidates) {
        // 1 件マージするたびに base は進み、レビュー完了や手動マージも並行して状態を
        // 動かす。 候補一覧は周回の開始時点のスナップショットなので、判定は必ず最新の
        // 記録で取り直す (でないと既にマージ済みの PR を再度マージしにいく)。
        const pullRequest = await this.store.getPullRequest(candidate.id);
        if (
          !pullRequest
          || pullRequest.status !== "open"
          || pullRequest.checkStatus !== "test_ok"
        ) continue;
        if (await handleRiskReassessment({ store: this.store, id: pullRequest.id, enabled: true,
          requeue: (pr) => this.#requeue(pr, { forceFullReview: true }), notify: this.notifyRisk })) continue;
        const decision = autoMergeDecision(await this.store.getPullRequest(pullRequest.id), settings);
        if (!decision.merge) {
          // 見送りは記録に残さない方針だったが、 「Test OK なのに何周しても
          // マージされない」 を説明できるのは、 この理由だけである。 状態は
          // 書き換えず、 ログにだけ落とす。
          this.log("auto_merge_skipped", {
            repository: pullRequest.repository,
            localPrId: pullRequest.id,
            number: pullRequest.number,
            reason: decision.reason,
          });
          continue;
        }
        summary.attempted += 1;
        try {
          await this.mergePullRequest(pullRequest.id, { humanApproved: false });
          await this.store.updatePullRequest(pullRequest.id, {
            autoMerge: autoMergeRecord({ merged: true, reason: decision.reason }),
          });
          summary.merged += 1;
        } catch (error) {
          summary.failed += 1;
          // mergePullRequest 側で action_required / 再審査へ落ちた PR はその状態が
          // 既に理由を語っている。 それ以外の失敗だけ autoMerge 記録に残す。
          if (!(error instanceof MergeConflictError) && !(error instanceof StaleReviewError)) {
            await this.store.updatePullRequest(pullRequest.id, {
              autoMerge: autoMergeRecord({
                merged: false,
                reason: `自動マージに失敗しました: ${
                  error instanceof Error ? error.message : String(error)
                }`,
              }),
            });
          }
        }
      }
      return summary;
    } finally {
      this.#sweeping = false;
    }
  }

  // Called once per completed review. The outcome is always recorded, including a
  // refusal, so the dashboard can say why a PR the human expected to disappear is
  // still waiting.
  async autoMergeIfEligible(id) {
    const pullRequest = await this.store.getPullRequest(id);
    if (!pullRequest) return null;
    const settings = this.loadSettings();
    if (await handleRiskReassessment({ store: this.store, id, enabled: settings.autoMergeEnabled,
      requeue: (pr) => this.#requeue(pr, { forceFullReview: true }), notify: this.notifyRisk })) {
      return this.store.getPullRequest(id);
    }
    const decision = autoMergeDecision(await this.store.getPullRequest(id), settings);
    if (!decision.merge) {
      if (!settings.autoMergeEnabled) return pullRequest;
      return this.store.updatePullRequest(id, {
        autoMerge: autoMergeRecord({ merged: false, reason: decision.reason }),
      });
    }
    try {
      await this.mergePullRequest(id, { humanApproved: false });
      return this.store.updatePullRequest(id, {
        autoMerge: autoMergeRecord({ merged: true, reason: decision.reason }),
      });
    } catch (error) {
      // スイープと同じ扱い: コンフリクト (action_required) と再審査行き (queued) は
      // mergePullRequest が既に状態で理由を語っている。 ここで記録を重ねると、
      // 再審査待ちの PR に古い失敗理由が貼りつく。
      if (error instanceof MergeConflictError || error instanceof StaleReviewError) {
        return this.store.getPullRequest(id);
      }
      return this.store.updatePullRequest(id, {
        autoMerge: autoMergeRecord({
          merged: false,
          reason: `自動マージに失敗しました: ${
            error instanceof Error ? error.message : String(error)
          }`,
        }),
      });
    }
  }

  #assertFastLaneAvailable() {
    if ((this.loadSettings().fastLaneSlots ?? 0) < 1) {
      throw new Error(
        "Fast lane is unavailable: configure at least 2 workers and reserve 1 or 2 fast-lane slots.",
      );
    }
  }
}
