import { DUAL_WRITE_DRIFT_KEY } from "../dual-write/dual-write-drift.mjs";
import { JOBS_COMPACTED_KEY } from "../job-compaction.mjs";
import { JOBS_IMPORTED_KEY, NEXT_FAST_LANE_KEY } from "../job-store.mjs";
import {
  PR_LIST_REVISION_KEY,
  PR_LIST_REVISION_SCHEMA_KEY,
  PR_LIST_REVISION_SCHEMA_VERSION,
} from "../pr-list-revision.mjs";
import { ANATOMIA_SPLIT_KEY } from "../pull-request-anatomia.mjs";
import { REVIEW_REPORT_SPLIT_KEY } from "../pull-request-review-report.mjs";
import { RETENTION_LAST_SUCCESS_KEY } from "../retention/retention-sweep.mjs";
import { COUNTER_SEQUENCES } from "../revisor-db.mjs";
import { NEXT_PR_NUMBER_KEY, STATE_IMPORTED_KEY } from "../state-store.mjs";

// 写しの道具 (spec/feature/state-db-copy.md) が写す表と、meta の鍵の扱い。
//
// 列の組は SQLite (src/sqlite-revisor-db.mjs ほか) と Postgres の台帳
// (src/postgres/migrations/) の両方と同じ。 ずれたら写す前に断る (SQLite は開いた DB の列を
// 比べ、Postgres は台帳の指紋が守る。 両方ともテストでこの表と突き合わせる)。
//
// 列の型:
//   text   SQLite TEXT / Postgres text (NUL を入れられない)
//   int4   SQLite INTEGER / Postgres integer
//   int8   SQLite INTEGER / Postgres bigint (数で受け取る。 安全な整数の範囲)
//   bytea  SQLite BLOB / Postgres bytea

function column(name, type, { nullable = true } = {}) {
  return Object.freeze({ name, type, nullable });
}

const id = (name = "id") => column(name, "text", { nullable: false });
const record = () => column("record", "text", { nullable: false });

/** 行を写す表。 meta は行としては写さない (下の鍵の扱い)。 */
export const COPY_TABLES = Object.freeze([
  { name: "repositories", primaryKey: ["id"], pageSize: 200, columns: [id(), record()] },
  { name: "pull_requests", primaryKey: ["id"], pageSize: 100, columns: [id(), record()] },
  // 版 1 の text の塊の表。 R-5 の apply の後は空のはずだが、行が残っていればそのまま写す
  // (アプリが優先して読み、掃除が新しい表へ移す)。
  { name: "pull_request_anatomia", primaryKey: ["id"], pageSize: 20, columns: [id(), record()] },
  { name: "pull_request_review_reports", primaryKey: ["id"], pageSize: 20, columns: [id(), record()] },
  {
    name: "pull_request_blobs",
    primaryKey: ["pull_request_id", "kind"],
    pageSize: 20,
    columns: [
      id("pull_request_id"),
      column("kind", "text", { nullable: false }),
      column("attempt_id", "text"),
      column("encoding", "text", { nullable: false }),
      column("sha256", "text", { nullable: false }),
      column("raw_bytes", "int4", { nullable: false }),
      column("stored_bytes", "int4", { nullable: false }),
      // gzip の本文。 Buffer のまま bytea へ写す。
      column("body", "bytea", { nullable: false }),
      column("updated_at", "text", { nullable: false }),
    ],
  },
  {
    name: "jobs",
    primaryKey: ["id"],
    pageSize: 100,
    columns: [
      id(),
      record(),
      column("status", "text"),
      column("review_lane", "text"),
      column("job_key", "text"),
      column("local_pr_id", "text"),
      column("repository", "text"),
      column("number", "int4"),
      column("attempts", "int4"),
      column("claimed_pid", "int4"),
      column("error", "text"),
      column("created_at", "text"),
      column("updated_at", "text"),
      column("fast_lane_sequence", "int8"),
    ],
  },
  {
    name: "job_previous_reviews",
    primaryKey: ["job_id"],
    pageSize: 20,
    columns: [
      id("job_id"),
      column("local_pr_id", "text"),
      column("attempt_id", "text"),
      column("created_at", "text"),
      record(),
    ],
  },
  {
    name: "push_handoffs",
    primaryKey: ["id"],
    pageSize: 200,
    columns: [
      id(),
      ...["digest", "document", "session_id", "status", "detail", "updated_at"]
        .map((name) => column(name, "text", { nullable: false })),
    ],
  },
].map((table) => Object.freeze({ ...table, primaryKey: Object.freeze(table.primaryKey), columns: Object.freeze(table.columns) })));

/** 採番の鍵。 SQLite は meta の「次に渡す番号」、Postgres は sequence。 */
export const COUNTERS = Object.freeze([
  Object.freeze({ key: NEXT_PR_NUMBER_KEY, sequence: COUNTER_SEQUENCES[NEXT_PR_NUMBER_KEY] }),
  Object.freeze({ key: NEXT_FAST_LANE_KEY, sequence: COUNTER_SEQUENCES[NEXT_FAST_LANE_KEY] }),
]);

/** PR 一覧の版。 写した先では、写す元と写す先のどちらよりも大きい値にする (一覧の cache を古い版と取り違えない)。 */
export const PR_LIST_REVISION = PR_LIST_REVISION_KEY;

/**
 * SQLite の一回きりの移行が済んだ印。 写す元の SQLite に全部が要る (済んでいない DB は形が違う:
 * 記録に解析結果が埋まったまま、jobs の列が空のまま、など)。 Postgres へは写さない
 * (Postgres は台帳の基準のスキーマから始まり、これらを読まない)。 Postgres から SQLite へ戻すときは、
 * 写す先の SQLite をアプリの開き方で作るので、アプリが書く。
 */
export const SQLITE_SHAPE_MARKERS = Object.freeze({
  [PR_LIST_REVISION_SCHEMA_KEY]: PR_LIST_REVISION_SCHEMA_VERSION,
  [STATE_IMPORTED_KEY]: null,
  [JOBS_IMPORTED_KEY]: null,
  [JOBS_COMPACTED_KEY]: null,
  [ANATOMIA_SPLIT_KEY]: null,
  [REVIEW_REPORT_SPLIT_KEY]: null,
});

/**
 * その DB の上で起きたことの印。 写さない: 保存期間の掃除が最後に済んだ時刻は、掃除を当てた DB の
 * 印で、写した先ではサーバが最初の掃除の後に自分で書く。 二重書きで影へ写せなかった書き込みの記録
 * (R-8) は、正本だった DB の上の出来事で、写した先には当てはまらない。
 */
export const LOCAL_MARKERS = Object.freeze([RETENTION_LAST_SUCCESS_KEY, DUAL_WRITE_DRIFT_KEY]);

/** meta の鍵の扱い。 知らない鍵は写す前に断る (黙って落とさない)。 */
export function metaKeyRole(key) {
  if (COUNTERS.some((counter) => counter.key === key)) return "counter";
  if (key === PR_LIST_REVISION) return "pr_list_revision";
  if (Object.hasOwn(SQLITE_SHAPE_MARKERS, key)) return "sqlite_shape_marker";
  if (LOCAL_MARKERS.includes(key)) return "local_marker";
  return null;
}
