-- Revisor の Postgres の台帳の 2 番目: PR の大きな塊を縮めて置く表 (設計 §2.2、R-5)。
--
-- Anatomia の解析結果と審査レポート本文を、アプリが gzip で縮めた bytea として置く
-- (src/pull-request-blobs.mjs)。 一覧・状態の取得はこの表を読まず、単一 PR を開いたときだけ読む。
-- SQLite の同じ表 (src/sqlite-revisor-db.mjs) と同じ列を持つ。
--
-- 版 1 の text の表 (pull_request_anatomia、pull_request_review_reports) は残す。 アプリはそこに
-- 行があればそちらを優先して読み、書くときに消し、残りは保存期間の掃除が小分けに移す
-- (SQLite と同じ動き)。 表を落とすのは切り替えの後の版で行う。
-- 一度当てた migration は書き換えない (src/postgres/migrations.mjs の凍結の checksum)。

CREATE TABLE pull_request_blobs (
  pull_request_id text COLLATE "C" NOT NULL,
  kind text COLLATE "C" NOT NULL,
  attempt_id text COLLATE "C",
  encoding text COLLATE "C" NOT NULL,
  sha256 text COLLATE "C" NOT NULL,
  raw_bytes integer NOT NULL,
  stored_bytes integer NOT NULL,
  body bytea NOT NULL,
  updated_at text COLLATE "C" NOT NULL,
  CONSTRAINT pull_request_blobs_pkey PRIMARY KEY (pull_request_id, kind),
  CONSTRAINT pull_request_blobs_kind CHECK (kind IN ('anatomia', 'review_report')),
  CONSTRAINT pull_request_blobs_encoding CHECK (encoding = 'gzip')
);

-- 本文はアプリが縮めてあるので、TOAST で縮め直さずに外へ置く。
ALTER TABLE pull_request_blobs ALTER COLUMN body SET STORAGE EXTERNAL;

CREATE TRIGGER pr_list_revision_pull_request_blobs
  AFTER INSERT OR UPDATE OR DELETE ON pull_request_blobs
  FOR EACH ROW EXECUTE FUNCTION revisor_bump_pr_list_revision();
