# 状態 DB に触ってよいプロセスの境界

状態 DB (PR 記録・審査キュー・登録リポジトリ・push handoff の台帳) を開くのは、Revisor サーバと
サーバが起動した審査ワーカーだけにする。CLI・管理下の pre-push hook・Praesidium は DB を開かず、
サーバの loopback API を通して読み書きする。

Postgres への移行 (状態 DB を SQLite から Postgres と KVS へ移す計画) の準備で、持ち主の判断
「CLI・hook と DB の境界は、サーバだけが DB に触る形にする」に沿う。

## なぜ

Postgres に移ると、DB に入るには資格情報が要る。資格情報は Excubitor が起動するサービスにだけ
渡る。CLI・hook・手で起動したワーカーは AI セッションのシェルから起動され、資格情報を受け取らない。

資格情報を CLI が読めるファイルに置く案もあったが、同じ OS ユーザーのプロセス (AI セッションを
含む) が DB に直接入れるようになる。DB に触るプロセスを 1 つに絞れば、資格情報も 1 つのプロセスに
しか要らない。

これで「CLI はサーバが落ちていても動く」という前提 (`daemonless-cli.md`) は変わる。審査の実行が
サーバの生存に依存しないこと (短命ワーカー) は変えないが、投入・参照・マージにはサーバが要る。

**利用者ごとの認証が無い点は変わらない。** 同じ PC のどのプロセスも、workflow token を読めれば
API を呼べる。この境界が減らすのは「DB の資格情報と、DB への直接の読み書き」まで。

## SPEC-DB-ACCESS-BOUNDARY: 役割

`src/cli.mjs` の起動部が、コマンドからプロセスの役割を決めて宣言する (`src/db-access-boundary.mjs`)。

| コマンド | 役割 | 状態 DB |
|---|---|---|
| `revisor serve` (`ui`) | server | 開く |
| `revisor run-worker` (サーバが起動したもの) | worker | 開く |
| `revisor run-worker` (手で起動したもの) | — | 起動を断る |
| それ以外 (`pr` / `repo` / `queue` / `sweep` / `publish-pending` / `push` / `guard-push` / `version services` ほか) | client | 開かない |
| Praesidium (`src/praesidium/cli.mjs`) | client | 開かない |

- client と宣言したプロセスで状態 DB を開こうとすると (`openRevisorDb`、旧 JSON の退避)、
  `DbBoundaryError` で止まる。DB のファイルは作られない。
- サーバはワーカーを起動するとき、環境に `REVISOR_DB_ROLE=worker` を付ける
  (`workerSpawnEnvironment`)。`run-worker` はこの印が無いと起動しない。ワーカーが自分の後継を
  起こすときも同じ印を付けるので、サーバから始まったワーカーだけが続く。
- 審査の中で走らせる登録テストには、この印を渡さない (`src/test-environment.mjs`)。
  審査対象のコードに DB の権限を引き継がない。
- 宣言の無いプロセス (テストやライブラリとしての読み込み) は制限しない。
- この印は認証ではない。同じ OS ユーザーのプロセスは環境変数を偽れる。守るのは「コードの経路
  として CLI・hook から DB を開かない」ことで、資格情報そのものの保護は、Postgres の資格情報を
  サーバの環境にだけ渡すことが担う。

## SPEC-DB-ACCESS-BOUNDARY-CREDENTIALS: 接続 URL の受け渡し

DB の接続 URL (`REVISOR_DATABASE_URL`、KVS の `REVISOR_KVS_URL`) と、テスト用の
`TEST_DATABASE_URL` / `TEST_KVS_URL` は、CLI の入口で `process.env` から取り出して手元に預かる
(`src/db-credentials.mjs` の `adoptDbCredentials`)。以後に起動する子プロセスは、明示して渡さない
限りこれらを受け取らない。

- サーバが起動するワーカーには、`workerSpawnEnvironment` が預かった URL (本番とテスト用) を
  戻す。ワーカーは審査の中で登録テストを走らせるので、テスト用の URL も要る。
- 審査の中の登録テストの子からは、`withoutDbAccess` (`withoutDbRole` と同じ所) が役割の印と
  接続 URL の類 (`*_DATABASE_URL` / `*_KVS_URL` / `PGPASSWORD` / `PGPASSFILE`) と、KVS を使う印
  (`REVISOR_KVS`、`kvs-signals.md`) をまとめて外す。
  本番の接続 URL は、どの登録テストにも渡らない。
- テスト用の URL は、DB が要ると宣言した登録テストの子にだけ渡す。
  - `.revisor/tests.json` の登録テストは `"database": true` を付けたものだけが受け取る
    (既定は `false`、真偽値以外は登録の誤り)。
  - Augur の台帳を持つリポジトリでは、`bus:<名前>` の印を付けたテストを、その bus ごとに分けて
    `augur test --bundle ids:… --bus <名前>` で走らせる。テスト用の URL を受け取るのは、
    `.augur/tests.config.json` の bus の `env` に `TEST_DATABASE_URL` か `TEST_KVS_URL` を
    挙げたものの単位だけ (`src/augur-test-buses.mjs`)。
- Postgres の実装も `openRevisorDb` の入口 (`assertDbAccessAllowed`) を通ってから接続する。

## CLI・hook が使う API

呼び出しの口は `src/revisor-api-client.mjs`。

- 場所は Excubitor が注入した `REVISOR_PORT`、無ければ Revisor 自身の置き場から引いた catalog。
  呼び出し元の cwd には依らない (hook は任意の登録 checkout で走る)。
- 読み取り (GET) は loopback だけで通る。ただし、ブラウザの別サイトのページから出た読み取り
  (`Origin` か `Sec-Fetch-Site` で分かる) には workflow token が要る。変更系と push handoff の台帳には、サーバと同じ
  workflow token を付ける。token はローカルの暗号化した設定から読み、引数にもログにも出さない。
- 期限は 1 本。通常は 2 分、マージ・後送・スイープ・リポジトリ登録はサーバの中で git と GitHub を
  待つので 60 分。fetch の 300 秒の応答ヘッダの打ち切りを避けるため node:http を使う。
- サーバに届かないときは `RevisorServerUnavailableError` で、DB には戻らない。

| CLI | API |
|---|---|
| `pr submit` | `POST /v1/local-prs` (送る前に同じ検証器で確かめる) |
| `pr list` / `pr unsynced` / `pr bypassed` | `GET /v1/local-prs?view=full` |
| `pr show` と番号を取る各コマンド | `GET /v1/local-prs/number/:n` |
| `pr retry` | `POST /v1/local-prs/:id/retry` |
| `pr retry --force` | `POST /v1/local-prs/:id/force-retry` (CLI 専用) |
| `pr fast-lane` / `pr close` | 既存の `/fast-lane` / `/close` |
| `pr merge [--defer-push]` | `POST /v1/local-prs/:id/merge` (本文 `{ "defer_push": true }` は任意) |
| `pr merge --bypass --reason` | `POST /v1/local-prs/:id/bypass-merge` (CLI 専用、実行者は `cli` に固定) |
| `pr bypass-reviewed` | `POST /v1/local-prs/:id/bypass-reviewed` |
| `repo register` / `repo list` / `repo divergence` | `POST` / `GET /v1/repositories` (divergence の git 比較は CLI のプロセスで行う) |
| `repo set-workflow` | `PATCH /v1/repositories/:name/workflow` |
| `repo notify` | `PATCH /v1/repositories/:name/notify` |
| `queue status` | `GET /v1/review-work` |
| `publish-pending` | `POST /v1/publish-pending` |
| `sweep` | `POST /v1/sweep` |
| `version services` | `GET /v1/repositories` と `/release-state`。サーバに届かなければ公開済みの版を空欄にして答える |
| `push` (ブランチ) | `GET /v1/repositories` (登録の照会だけ。送出は CLI のプロセス) |
| `push --handoff` | `/v1/push-handoffs` (台帳の find / create / transition)。承認待ちと送出は CLI のプロセス |
| pre-push hook (`guard-push`) | `GET /v1/repositories` と `POST /v1/repositories/:name/push-guard` |

「CLI 専用」の経路 (`force-retry`・`bypass-merge`) は、UI と Concordia が呼ばない経路という意味で、
呼ぶ側の区別は workflow token だけ。一般の `retry` は今までどおり `force` を受け付けない。

## hook とサーバの停止

pre-push hook は登録を照会できないと push を通さない (fail closed)。サーバが止まっている間は、
管理下のリポジトリから GitHub へ push できない。Revisor 自身の公開 (サーバとワーカーの git push)
もこの hook を通るので、ワーカーが動いている間にサーバを止めると、その間の公開は失敗して保留に
落ち、`revisor publish-pending` で後送する。

## 運用者の保守の道具

保存期間を既存の DB に当てる道具 (`scripts/state-retention.mjs`、`state-retention.md` の
SPEC-STATE-RETENTION-EXISTING-DB) は、サーバを止めた状態で運用者が手で走らせ、DB を直接開く。
CLI の入口 (`cli.mjs`) を通らず役割の宣言を持たないので、境界の印では断られない。書き込む
`apply` と `vacuum` は `--service-stopped` を要求し、審査ワーカーが動いていれば断る。Revisor の
コードはこの道具を呼ばない。

状態 DB を SQLite と Postgres の間で写す道具 (`scripts/state-db-copy.mjs`、`state-db-copy.md` の
SPEC-STATE-DB-COPY-BOUNDARY) も同じ扱いにする。サーバを止めた状態か試し実行で運用者が手で走らせ、
本番の `REVISOR_DATABASE_URL` は読まず、運用者が env に置く作業用の DB の URL
(`REVISOR_COPY_DATABASE_URL`) だけを使う (サービスの URL と同じなら断る)。

## 残っているもの

- サーバが壊れて起動しないときに、Revisor を通さずに変更を入れる経路は無い (以前のバイパス
  マージは CLI が DB を直接開けることが前提だった)。復旧は Excubitor でサーバを戻すか、人が git で
  直接扱う。
- `revisor.db` のパス (`resolveStateAnchorPath`) は、DB を開くためではなく publication lock と
  merge 用の複製の置き場を決めるために、CLI と Praesidium も引き続き使う。Postgres へ移ったあとも
  この置き場は変えない (`postgres-state-db.md` の「状態の錨」)。
