-- Revisor の Postgres の台帳の 1 番目: SQLite の最終形を写した基準のスキーマ。
--
-- SQLite の状態 DB (src/sqlite-revisor-db.mjs、src/job-columns.mjs、src/job-previous-review.mjs、
-- src/push-handoff-store.mjs、src/pr-list-revision.mjs) と同じ表・列・索引を持つ。
-- 一度当てた migration は書き換えない (src/postgres/migrations.mjs の凍結の checksum)。
--
-- 方言の違いの扱い:
-- - record などの JSON は text に置く。 jsonb は文字列の中の \u0000 を受け付けず、キーの順序も
--   変えるため、SQLite と同じく JSON.stringify の結果をそのまま持つ。
-- - 並び順と比較に使う文字列の列は COLLATE "C" (SQLite の既定の BINARY と同じ並び)。
-- - 連番 (PR の番号、fast レーンの順序) は sequence。
-- - PR 一覧の版 (meta の pr_list_revision) は、書き込みと同じトランザクションの trigger で上げる。

CREATE TABLE meta (
  key text COLLATE "C" PRIMARY KEY,
  value text NOT NULL
);

CREATE TABLE repositories (
  id text COLLATE "C" PRIMARY KEY,
  record text NOT NULL
);

CREATE TABLE pull_requests (
  id text COLLATE "C" PRIMARY KEY,
  record text NOT NULL
);

CREATE TABLE pull_request_anatomia (
  id text COLLATE "C" PRIMARY KEY,
  record text NOT NULL
);

CREATE TABLE pull_request_review_reports (
  id text COLLATE "C" PRIMARY KEY,
  record text NOT NULL
);

CREATE TABLE jobs (
  id text COLLATE "C" PRIMARY KEY,
  record text NOT NULL,
  status text COLLATE "C",
  review_lane text COLLATE "C",
  job_key text COLLATE "C",
  local_pr_id text COLLATE "C",
  repository text COLLATE "C",
  number integer,
  attempts integer,
  claimed_pid integer,
  error text,
  created_at text COLLATE "C",
  updated_at text COLLATE "C",
  fast_lane_sequence bigint
);

CREATE INDEX jobs_queue_order ON jobs (status, review_lane, fast_lane_sequence, created_at);
CREATE INDEX jobs_job_key ON jobs (job_key);
CREATE INDEX jobs_local_pr_id ON jobs (local_pr_id);
CREATE INDEX jobs_created_at ON jobs (created_at);

CREATE TABLE job_previous_reviews (
  job_id text COLLATE "C" PRIMARY KEY,
  local_pr_id text COLLATE "C",
  attempt_id text COLLATE "C",
  created_at text COLLATE "C",
  record text NOT NULL
);

CREATE TABLE push_handoffs (
  id text COLLATE "C" PRIMARY KEY,
  digest text NOT NULL,
  document text NOT NULL,
  session_id text NOT NULL,
  status text COLLATE "C" NOT NULL,
  detail text NOT NULL,
  updated_at text COLLATE "C" NOT NULL
);

CREATE SEQUENCE revisor_pull_request_number_seq AS bigint START WITH 1 MINVALUE 1;
CREATE SEQUENCE revisor_fast_lane_seq AS bigint START WITH 1 MINVALUE 1;

INSERT INTO meta (key, value) VALUES ('pr_list_revision', '0');

CREATE FUNCTION revisor_bump_pr_list_revision() RETURNS trigger
LANGUAGE plpgsql
AS $$
BEGIN
  UPDATE meta SET value = (value::bigint + 1)::text WHERE key = 'pr_list_revision';
  RETURN NULL;
END;
$$;

CREATE TRIGGER pr_list_revision_pull_requests
  AFTER INSERT OR UPDATE OR DELETE ON pull_requests
  FOR EACH ROW EXECUTE FUNCTION revisor_bump_pr_list_revision();
CREATE TRIGGER pr_list_revision_pull_request_anatomia
  AFTER INSERT OR UPDATE OR DELETE ON pull_request_anatomia
  FOR EACH ROW EXECUTE FUNCTION revisor_bump_pr_list_revision();
CREATE TRIGGER pr_list_revision_pull_request_review_reports
  AFTER INSERT OR UPDATE OR DELETE ON pull_request_review_reports
  FOR EACH ROW EXECUTE FUNCTION revisor_bump_pr_list_revision();
CREATE TRIGGER pr_list_revision_repositories
  AFTER INSERT OR UPDATE OR DELETE ON repositories
  FOR EACH ROW EXECUTE FUNCTION revisor_bump_pr_list_revision();
