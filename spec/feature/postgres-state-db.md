# 状態 DB の Postgres 実装

状態 DB (PR 記録・審査キュー・登録リポジトリ・push handoff の台帳) を、SQLite に加えて Postgres
でも開けるようにする。DB の移行計画の R-4 にあたる。切り替え (どちらで動かすかを本番で変える)・
SQLite からの写しはこの段では扱わない (R-7 の `state-db-copy.md`)。大きな塊の置き場と保存期間は R-5 (`state-retention.md`)。

## SPEC-POSTGRES-STATE-DB: どちらで開くか

`src/db-target.mjs` の `resolveDbTarget(env)` が決める。

| `REVISOR_DB_BACKEND` | 開くもの |
|---|---|
| 無し / `sqlite` | 今までどおりの SQLite file (`revisor.db`) |
| `postgres` | `REVISOR_DATABASE_URL` の Postgres。URL が無ければ起動を断る (SQLite へは戻らない) |
| それ以外 | 設定の誤りとして断る |

- `REVISOR_DB_DUAL_WRITE=1` を足すと二重書き (R-8。`state-db-dual-write.md`) になり、
  `REVISOR_DB_BACKEND` の側が正本、もう片側が影になる。
- 本番の環境に `REVISOR_DB_BACKEND` と `REVISOR_DB_DUAL_WRITE` を置くのは、`state-db-dual-write.md` の
  運用者の手順に従うときだけ。二重書きを外して `postgres` だけにする切り替えは R-9。
- 接続 URL は `PostgresTarget` の中に閉じ、`toJSON` や文字列化で出ない。受け渡しの決まりは
  `db-access-boundary.md` の SPEC-DB-ACCESS-BOUNDARY-CREDENTIALS。
- どちらの実装も `openRevisorDb` の入口 (`assertDbAccessAllowed`) を通る。client と宣言した
  プロセスでは、Postgres にも接続しない。
- `postgres` のドライバ (postgres.js) は `src/postgres/postgres-connection.mjs` だけが読み込む。
  Postgres を選ばなければ読み込まれない。

## SPEC-POSTGRES-STATE-DB-SCHEMA: スキーマと台帳

- スキーマは `src/postgres/migrations/` の番号付き SQL。適用済みの版は `schema_migrations`
  (版・名前・checksum・適用時刻) に記録する。
- 適用した版の SQL は凍結する。checksum (改行を LF にそろえた SHA-256) を
  `src/postgres/migrations.mjs` に固定し、ファイルが変わっていたら適用も起動も断る。
  直したいときは次の版を足す。
- DB に、手元が知らない版が記録されていたら断る (新しい Revisor が適用した DB を古い Revisor で
  開かない)。
- 適用は session の advisory lock で 1 本ずつにする。各版は 1 つの transaction で、SQL と台帳の
  行を一緒に入れる。
- 適用のあと、pg_catalog から読んだ形 (表・列・制約・索引・trigger・関数・sequence) の
  fingerprint を `EXPECTED_SCHEMA_FINGERPRINT` と比べ、違えば断る。手で足した列や索引も
  ずれとして見つける。
- 読み取り専用で開くときは適用せず、台帳と fingerprint を確かめるだけにする。

版の一覧:

| 版 | 名前 | 中身 |
|---|---|---|
| 1 | `baseline` | SQLite の最終形を写した基準のスキーマ (R-4) |
| 2 | `pull_request_blobs` | 大きな塊を縮めて置く表 (R-5、`state-retention.md` の SPEC-STATE-RETENTION-BLOBS)。版 1 の text の塊の表は残す |

表の形は SQLite と同じ列を持つ。違いは次のとおり。

- 大きな塊の本文 (`pull_request_blobs.body`) は bytea (SQLite は BLOB)。アプリが gzip で縮める。
- 記録 (`record` 列) は jsonb ではなく text に入れる。NUL を含む文字列とキーの順を SQLite と
  同じに保つため。
- 文字列のキーは `COLLATE "C"` にする。並びを SQLite (バイト順) とそろえる。
- PR 番号と fast lane の順番は sequence (`revisor_pull_request_number_seq` /
  `revisor_fast_lane_seq`) から取る。SQLite は `meta` の counter のまま。
- PR 一覧の版 (`meta.pr_list_revision`) は、行の trigger が上げる。

## SPEC-POSTGRES-STATE-DB-TRANSACTIONS: 書き込みの順番

- 書き込みの transaction (`mode: "write"`) は、始めに transaction の advisory lock
  (`revisor.state-write`) を取る。SQLite の `BEGIN IMMEDIATE` と同じく、書き込みを 1 本ずつに
  する。
- 審査キュー (jobs) の書き込みは `mode: "rows"` で、全体の lock を取らずに行の lock
  (`FOR UPDATE` / `FOR UPDATE SKIP LOCKED`) で守る (R-6。`kvs-signals.md` の SPEC-KVS-SIGNALS-ROW-LOCKS)。
- 読み取りの transaction は `REPEATABLE READ READ ONLY`。
- placeholder は今までの `?` のまま書き、`src/postgres/sql-placeholders.mjs` が `$n` に直す。
  文字列・識別子・注釈・dollar quote の中の `?` は直さない。
- transaction の長さと回数の上限、直列の順番は SQLite と同じ DB port (`src/db-port.mjs`) が
  持つ。

## SPEC-POSTGRES-STATE-DB-ERRORS: DB の誤りの伝え方

Postgres の誤りは `src/db-error.mjs` の `redactDbError` を通して `RevisorDbError` に変える。

- 残すのは、実装の種類・SQLSTATE・表の名前・制約の名前だけ。いずれも決まった形 (英大文字と数字、
  小文字の識別子) に合うときだけ残す。
- `DETAIL`・`HINT`・`WHERE`・元の message・bind した値・元の誤り (`cause`) は持たない。
  行の値や接続 URL が誤りの文やログに漏れない。
- スキーマの台帳の誤りは `RevisorSchemaError` で、版の番号と理由だけを持つ。

## SPEC-POSTGRES-STATE-DB-ANCHOR: 状態の錨

publication lock・merge 用の複製・ワーカーの置き場は、今まで `revisor.db` のパスから決めていた。
Postgres に移っても、この置き場は変えない。

- パスは `resolveStateAnchorPath(env)` (旧 `resolveDbPath`) が返す。既定は Revisor の設定
  フォルダの `revisor.db`。どちらの実装を使っても同じ値で、Postgres のときは DB の file が無くても
  置き場の基準として使う。
- 置き場を変えないので、切り替えの前後で古いプロセスと新しいプロセスが同じ lock を見る。
- CLI と Praesidium は DB を開かずにこの値だけを使う。

## SPEC-POSTGRES-STATE-DB-TESTS: テスト

- 状態 DB の振る舞いは `test/shared/revisor-db-contract.mjs` の 1 つの契約で書き、
  SQLite (`test/revisor-db-contract-sqlite.test.mjs`) と Postgres
  (`test/db/revisor-db-contract-postgres.test.mjs`) の両方で走らせる。
- Postgres のテストは `test/db/` に置き、`npm run test:db` で走らせる。`npm test` には入らない。
  - テストの DB は `@ludiars/test-db` (`lib/test-db` に写したもの。手で直さない) が、
    migration の版の組から決めた key (`migrationSetKey()`) のひな形を作り、テストごとに複製する。
  - `TEST_DATABASE_URL` が無いと、`npm run test:db` は飛ばさずに失敗する。DB のテストが
    走らなかったことを通ったことにしない。
- Revisor 自身の審査では、運用者がテスト用の Postgres を用意したあと、`.revisor/tests.json` に
  `"database": true` の登録テスト (`npm run test:db`) を足す。それまで Postgres 側のテストは
  審査では走らない。

## 先の段へ渡すもの

- SQLite から写すとき (R-7): sequence を `meta` の次の PR 番号と次の fast lane の順番に
  `setval` する。text に入れられない値 (NUL を含む記録など) が無いかを写す前に数える。
  → `state-db-copy.md` (`scripts/state-db-copy.mjs`) で実装した。
- KVS を入れる段 (R-6): 審査キューの書き込みを行ごとの lock (`SKIP LOCKED`) に変えた
  (`kvs-signals.md`)。PR の記録の書き込みは全体の lock のまま。
- 大きな塊の置き場 (R-5): 版 2 の `pull_request_blobs` (bytea) に決めた (`state-retention.md`)。
  写すとき (R-7) は、写す前に SQLite 側で保存期間を当てて塊を新しい置き場へ移し終えておく
  (`scripts/state-retention.mjs apply`)。それでも版 1 の text の表に行が残っていれば、
  そのまま写してよい (アプリが優先して読み、掃除が移す)。版 1 の塊の表を落とすのは切り替えの後の版。
