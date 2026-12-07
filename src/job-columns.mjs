import { normalizeReviewLane } from "./review-lane.mjs";
import { withImmediateTransaction } from "./revisor-db.mjs";

// 審査キューの「キューとして要る値」を jobs の列に出す。
//
// 以前は `state()` と `claimNext` が `json_extract(record, ...)` で全行の JSON を読み直していた。
// SQLite は JSON を 1 行ずつ全部読んで解析するので、 終わった job が抱えた前回の審査記録
// (合計 225 MB) を数百 ms ごとに読み直すことになり、 NOMEM の原因になった。 状態・レーン・
// 並び順を列と索引で持てば、 キュー操作は record に触れない。
//
// 列の組は、 後で Postgres の jobs 表 (`SELECT … FOR UPDATE SKIP LOCKED` で取り出す) に
// そのまま写せる形にしてある。 record は正本の JSON として残す (旧コードのプロセスが
// 切り替えの途中でも読み書きできるように)。

const COLUMNS = Object.freeze([
  ["status", "TEXT"],
  ["review_lane", "TEXT"],
  ["job_key", "TEXT"],
  ["local_pr_id", "TEXT"],
  ["repository", "TEXT"],
  ["number", "INTEGER"],
  ["attempts", "INTEGER"],
  ["claimed_pid", "INTEGER"],
  ["error", "TEXT"],
  ["created_at", "TEXT"],
  ["updated_at", "TEXT"],
  ["fast_lane_sequence", "INTEGER"],
]);

const INDEXES = Object.freeze([
  // claimNext の取り出し順 (レーン → fast の順序番号 → 投入時刻) をそのまま辿る。
  // `status IS NULL` (列が未設定の行) の検出にも使う。
  "CREATE INDEX IF NOT EXISTS jobs_queue_order ON jobs"
    + " (status, review_lane, fast_lane_sequence, created_at)",
  "CREATE INDEX IF NOT EXISTS jobs_job_key ON jobs (job_key)",
  "CREATE INDEX IF NOT EXISTS jobs_local_pr_id ON jobs (local_pr_id)",
  "CREATE INDEX IF NOT EXISTS jobs_created_at ON jobs (created_at)",
]);

const COLUMN_NAMES = COLUMNS.map(([name]) => name);

/** 状態表示・取り出しで読む列。 record は含めない。 */
export const JOB_SUMMARY_COLUMNS = ["id", ...COLUMN_NAMES].join(", ");

function missingColumns(database) {
  const present = new Set(database.prepare("PRAGMA table_info(jobs)").all().map((column) => column.name));
  return COLUMNS.filter(([name]) => !present.has(name));
}

function missingIndexes(database) {
  const present = new Set(database
    .prepare("SELECT name FROM sqlite_master WHERE type = 'index' AND tbl_name = 'jobs'")
    .all()
    .map((row) => row.name));
  return INDEXES.filter((statement) => !present.has(statement.split(" ")[5]));
}

/**
 * 列と索引を足す。 揃っていれば読むだけで終わり、 書き込みロックを取らない
 * (ワーカーと CLI は頻繁に開く)。 足すときは別プロセスと競らないよう、
 * ロックを取ってから数え直す。
 */
export function ensureJobColumns(database) {
  if (missingColumns(database).length === 0 && missingIndexes(database).length === 0) return;
  withImmediateTransaction(database, () => {
    for (const [name, type] of missingColumns(database)) {
      // 名前と型は上の固定の表から来る。 外からの入力は混ざらない。
      database.exec(`ALTER TABLE jobs ADD COLUMN ${name} ${type}`);
    }
    for (const statement of INDEXES) database.exec(statement);
  });
}

function integerOrNull(value) {
  return Number.isSafeInteger(value) ? value : null;
}

/** job の記録から列の値を作る。 レーンは旧記録の欠けを標準レーンへ寄せた値。 */
export function jobColumnValues(job) {
  const fastLaneSequence = integerOrNull(job.fastLaneSequence);
  return {
    status: job.status ?? null,
    review_lane: normalizeReviewLane(job.reviewLane ?? job.request?.reviewLane),
    job_key: job.key ?? null,
    local_pr_id: job.localPrId ?? job.request?.localPrId ?? null,
    repository: job.request?.repository ?? null,
    number: integerOrNull(job.request?.number),
    attempts: integerOrNull(job.attempts) ?? 0,
    claimed_pid: integerOrNull(job.claimedPid),
    error: job.error ?? null,
    created_at: job.createdAt ?? null,
    updated_at: job.updatedAt ?? null,
    fast_lane_sequence: fastLaneSequence !== null && fastLaneSequence > 0 ? fastLaneSequence : null,
  };
}

/** record と列を同じ書き込みで保存する。 */
export function saveJobRow(database, job, record = job) {
  const values = jobColumnValues(job);
  const assignments = COLUMN_NAMES.map((name) => `${name} = excluded.${name}`).join(", ");
  database.prepare(
    `INSERT INTO jobs (id, record, ${COLUMN_NAMES.join(", ")})`
    + ` VALUES (?, ?, ${COLUMN_NAMES.map(() => "?").join(", ")})`
    + ` ON CONFLICT(id) DO UPDATE SET record = excluded.record, ${assignments}`,
  ).run(job.id, JSON.stringify(record), ...COLUMN_NAMES.map((name) => values[name]));
}

/** 列だけから組み立てた表示用の射影。 形は以前の `json_extract` 版と同じ。 */
export function jobSummaryFromRow(row) {
  return {
    id: row.id,
    key: row.job_key,
    localPrId: row.local_pr_id,
    status: row.status,
    reviewLane: row.review_lane,
    attempts: row.attempts,
    claimedPid: row.claimed_pid,
    error: row.error,
    createdAt: row.created_at,
    updatedAt: row.updated_at,
    fastLaneSequence: row.fast_lane_sequence,
    request: {
      localPrId: row.local_pr_id,
      repository: row.repository,
      number: row.number,
      reviewLane: row.review_lane,
    },
  };
}

/** 列が未設定の行があるか。 索引を引くだけなので毎回呼んでよい。 */
export function hasUnindexedJobs(database) {
  return database.prepare("SELECT 1 FROM jobs WHERE status IS NULL LIMIT 1").get() !== undefined;
}

/**
 * 列が未設定の行に、 record から列を埋める。
 *
 * 列を足す前の行と、 切り替えの途中で旧コードのプロセスが `(id, record)` だけで書いた行
 * (`INSERT OR REPLACE` は行を作り直すので、 列が空に戻る) がこれに当たる。
 * 呼び出し側の書き込みトランザクションの中で呼ぶ。
 */
export function backfillJobColumns(database) {
  const rows = database.prepare("SELECT id FROM jobs WHERE status IS NULL").all();
  const select = database.prepare("SELECT record FROM jobs WHERE id = ?");
  for (const { id } of rows) {
    const row = select.get(id);
    if (!row) continue;
    const job = JSON.parse(row.record);
    saveJobRow(database, { ...job, id }, job);
  }
  return rows.length;
}
