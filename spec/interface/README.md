---
type: interface
title: "Revisor の API の一覧"
description: "Revisor が出すすべての API の一覧と、共通の決まり。"
service: revisor
domain: ui-http-boundary
status: draft
related:
  - ./local-pr.md
  - ./repository.md
  - ./quiz.md
  - ./push-handoff.md
  - ./service.md
  - ./service-link.md
  - ./cli.md
  - ../architecture.md
updated: 2026-12-30
---

# Revisor の API の一覧

書式は AIFormat の [FORMAT_API.md](https://github.com/LUDIARS/AIFormat/blob/main/FORMAT_API.md) に従う。対象は C++ 版 (`native/`) とし、
Node 版に新しい口は足さない。

- **定義は次の形、「今の口」は動いている形**である。サービス間 transport は、C++ 版が、下の一覧で番号の付いた操作だけを受ける
  ([service-link.md](./service-link.md)。設定しなければ開かない)。画面の口でチェーンで動くのは、C++ 版の画面 (HTTPS と WebSocket) の
  [`local-pr.review`](./local-pr.md#今の実装-c-版の画面の口) だけである。どの定義も、切り替えが済むまで
  今の口を残す。消すのは、使う相手が全部移ったことを確かめ、K.M. の了承を得た後とする。
- `/v1/…` は CLI とほかのサービス、`/api/…` は画面の口で、同じ仕事が二つに分かれている物が多い。定義は一つにまとめた。
- 画面の口は HTTPS と WebSocket のまま使う。チェーンの封筒は AIFormat の
  [chain-carriage.md](https://github.com/LUDIARS/AIFormat/blob/main/protocol/chain-carriage.md) の形で運ぶ。

## 一覧

### ローカル PR

| 名前 | 口 | 答え方 | `waitMs` / `timeoutMs` | 副作用 | 使う相手 |
|---|---|---|---|---|---|
| [`local-pr.submit`](./local-pr.md#local-prsubmit) | サービス間 transport (`0x0803`)。今は `POST /v1/local-prs`、`POST /api/local-prs` | チェーン | 1000 / 36000000 | あり | `concordia`、`browser`、`cli` |
| [`local-pr.review`](./local-pr.md#local-prreview) | サービス間 transport (`0x0804`)。今は `POST /v1/local-prs/:id/retry`、`POST /v1/local-prs/:id/force-retry`、`POST /api/local-prs/:id/retry` (C++ 版は、本文に `ctx` があればチェーンで返す) | チェーン | 1000 / 35160000 | あり | `concordia`、`browser`、`cli` |
| [`local-pr.merge`](./local-pr.md#local-prmerge) | サービス間 transport (`0x0805`)。今は `POST /v1/local-prs/:id/merge`、`POST /v1/local-prs/:id/bypass-merge`、`POST /api/local-prs/:id/merge` | チェーン | 1000 / 4500000 | あり | `concordia`、`browser`、`cli` |
| [`local-pr.sweep`](./local-pr.md#local-prsweep) | サービス間 transport (未割り当て)。今は `POST /v1/sweep` | チェーン | 1000 / 14400000 | あり | `cli` |
| [`local-pr.publish-pending`](./local-pr.md#local-prpublish-pending) | サービス間 transport (未割り当て)。今は `POST /v1/publish-pending` | チェーン | 1000 / 3600000 | あり | `cli` |
| [`local-pr.list`](./local-pr.md#local-prlist) | サービス間 transport (`0x0801`)。今は `GET /v1/local-prs`、`GET /api/local-prs` | 単発 | 1000 / - | なし | `concordia`、`concordia_worker_…`、`memoria`、`augur`、`browser`、`cli` |
| [`local-pr.read`](./local-pr.md#local-prread) | サービス間 transport (`0x0802`)。今は `GET /v1/local-prs/:id`、`GET /v1/local-prs/number/:n`、`GET /api/local-prs/:id` | 単発 | 1000 / - | なし | `concordia`、`concordia_worker_…`、`browser`、`cli` |
| [`local-pr.report.read`](./local-pr.md#local-prreportread) | サービス間 transport (`0x0809`)。今は `local-pr.read` の応答の中 | 単発 | 1000 / - | なし | `concordia`、`browser`、`cli` |
| [`local-pr.promote`](./local-pr.md#local-prpromote) | サービス間 transport (`0x080a`)。今は `POST /v1/local-prs/:id/fast-lane`、`POST /api/local-prs/:id/fast-lane` | 単発 | 1000 / - | あり | `concordia`、`browser`、`cli` |
| [`local-pr.close`](./local-pr.md#local-prclose) | サービス間 transport (`0x080b`)。今は `POST /v1/local-prs/:id/close`、`POST /api/local-prs/:id/close` | 単発 | 1000 / - | あり | `concordia`、`browser`、`cli` |
| [`local-pr.bypass-review.record`](./local-pr.md#local-prbypass-reviewrecord) | サービス間 transport (未割り当て)。今は `POST /v1/local-prs/:id/bypass-reviewed` | 単発 | 1000 / - | あり | `cli` |
| [`local-pr.verification.record`](./local-pr.md#local-prverificationrecord) | サービス間 transport (`0x080c`)。今は `POST /v1/local-prs/:id/verification` (C++ 版だけ)、`POST /api/local-prs/:id/verification` | 単発 | 1000 / - | あり | `augur` |
| [`state.wait`](./local-pr.md#statewait) | サービス間 transport (`0x080d`、仮)。同じ PC からは `GET /v1/state/wait` と `GET /v1/state/local-prs` ([鍵無し](./local-pr.md#同じ-pc-だけの口-http)) | 単発 | 11000 / - | なし | `concordia`、`concordia_worker_…` |
| [`local-pr.files.list`](./local-pr.md#local-prfileslist) | `GET /api/local-prs/:id/files` | チェーン (HTTPS と WebSocket) | 1000 / 120000 | なし | `browser` |
| [`local-pr.diff.read`](./local-pr.md#local-prdiffread) | `GET /api/local-prs/:id/diff` | チェーン (HTTPS と WebSocket) | 1000 / 120000 | なし | `browser` |

### リポジトリと公開

| 名前 | 口 | 答え方 | `waitMs` / `timeoutMs` | 副作用 | 使う相手 |
|---|---|---|---|---|---|
| [`repository.register`](./repository.md#repositoryregister) | サービス間 transport (未割り当て)。今は `POST /v1/repositories`、`POST /api/repositories` | チェーン | 1000 / 600000 | あり | `browser`、`cli` |
| [`repository.list`](./repository.md#repositorylist) | サービス間 transport (`0x0808`)。今は `GET /v1/repositories`、`GET /api/repositories` | 単発 | 1000 / - | なし | `concordia`、`browser`、`cli` |
| [`repository.notify.update`](./repository.md#repositorynotifyupdate) | サービス間 transport (未割り当て)。今は `PATCH /v1/repositories/:id/notify` | 単発 | 1000 / - | あり | `cli` |
| [`repository.workflow.update`](./repository.md#repositoryworkflowupdate) | サービス間 transport (未割り当て)。今は `PATCH /v1/repositories/:id/workflow` | 単発 | 1000 / - | あり | `cli` |
| [`repository.push-guard.record`](./repository.md#repositorypush-guardrecord) | サービス間 transport (未割り当て)。今は `POST /v1/repositories/:id/push-guard` | 単発 | 1000 / - | あり | `cli` |
| [`repository.changes.read`](./repository.md#repositorychangesread) | サービス間 transport (`0x0807`)。今は `GET /v1/repositories/:id/changes` | チェーン | 1000 / 120000 | なし | `concordia` |
| [`release.state.read`](./repository.md#releasestateread) | サービス間 transport (未割り当て)。今は `GET /v1/repositories/:id/release-state`、`GET /api/releases` | チェーン | 1000 / 300000 | なし | `browser`、`cli` |
| [`release.version.initialize`](./repository.md#releaseversioninitialize) | `POST /api/releases/:id/initialize` | チェーン (HTTPS と WebSocket) | 1000 / 900000 | あり | `browser` |
| [`release.publish`](./repository.md#releasepublish) | サービス間 transport (未割り当て)。今は `POST /v1/repositories/:id/releases`、`POST /api/releases/:id/publish` | チェーン | 1000 / 1800000 | あり | `browser`、`cli` |
| [`service.version.read`](./repository.md#serviceversionread) | サービス間 transport (`0x0806`)。今は `GET /v1/service-versions` | チェーン | 1000 / 30000 | なし | `concordia` |

### 承認済み push の受け渡し

| 名前 | 口 | 答え方 | `waitMs` / `timeoutMs` | 副作用 | 使う相手 |
|---|---|---|---|---|---|
| [`push-handoff.create`](./push-handoff.md#push-handoffcreate) | サービス間 transport (未割り当て)。今は `POST /v1/push-handoffs` | 単発 | 1000 / - | あり | `cli` |
| [`push-handoff.read`](./push-handoff.md#push-handoffread) | サービス間 transport (未割り当て)。今は `GET /v1/push-handoffs/:id` | 単発 | 1000 / - | なし | `cli` |
| [`push-handoff.transition`](./push-handoff.md#push-handofftransition) | サービス間 transport (未割り当て)。今は `POST /v1/push-handoffs/:id/transition` | 単発 | 1000 / - | あり | `cli` |

### クイズ (今の口は `/v1/quizzes` と `/api/quizzes` の両方)

| 名前 | 口 | 答え方 | `waitMs` / `timeoutMs` | 副作用 | 使う相手 |
|---|---|---|---|---|---|
| [`quiz.generate`](./quiz.md#quizgenerate) | サービス間 transport (未割り当て)。今は `POST …/daily`、`POST …/sweep`、`POST …/:id/retry` | チェーン | 1000 / 7200000 | あり | `concordia`、`browser` |
| [`quiz.list`](./quiz.md#quizlist) | サービス間 transport (未割り当て)。今は `GET …` | 単発 | 1000 / - | なし | `concordia`、`browser` |
| [`quiz.read`](./quiz.md#quizread) | サービス間 transport (未割り当て)。今は `GET …/:id` | 単発 | 1000 / - | なし | `concordia`、`browser` |
| [`quiz.attempt.submit`](./quiz.md#quizattemptsubmit) | サービス間 transport (未割り当て)。今は `POST …/:id/attempts` | 単発 | 1000 / - | あり | `concordia`、`browser` |

### サービスの状態と画面

| 名前 | 口 | 答え方 | `waitMs` / `timeoutMs` | 副作用 | 使う相手 |
|---|---|---|---|---|---|
| [`service.health.read`](./service.md#servicehealthread) | `GET /api/health`、`GET /health` | 単発 | 1000 / - | なし | `excubitor`、`concordia`、`cli` |
| [`review.queue.read`](./service.md#reviewqueueread) | サービス間 transport (未割り当て)。今は `GET /v1/review-work`、`GET /api/review-work`、`GET /api/jobs` | 単発 | 1000 / - | なし | `browser`、`cli` |
| [`test-workflow.read`](./service.md#test-workflowread) | サービス間 transport (未割り当て)。今は `GET /v1/test-workflow`、`GET /api/test-workflow` | 単発 | 1000 / - | なし | `browser` |
| [`settings.read`](./service.md#settingsread) | `GET /api/settings` | 単発 | 1000 / - | なし | `browser` |
| [`settings.update`](./service.md#settingsupdate) | `PUT /api/settings` | 単発 | 1000 / - | あり | `browser` |
| [`settings.allowed-hosts.update`](./service.md#settingsallowed-hostsupdate) | `PUT /api/settings/allowed-hosts` | 単発 | 1000 / - | あり | `browser` |
| [`local-pr.events`](./service.md#local-prevents) | WebSocket `GET /v1/pr-events` | 単発 (知らせだけ) | - / - | なし | `browser` |
| [`ui.page.read`](./service.md#uipageread) | `GET /`、`/dashboard`、`/releases`、`/quizzes`、`/settings` | 単発 | 1000 / - | なし | `browser` |

### CLI

サーバの API を呼ぶコマンドは上の表の `cli` に入る。自分で仕事をするコマンド (`push`、`guard-push`、`repo divergence`、`cloud-build`、
`version`、`config`、`secret`、`serve`、`run-worker`) は [cli.md](./cli.md) にある。

### Revisor から呼ぶ先

受け手の定義が正である。ここには、今どこへ何を送っているかだけを書く。

| 相手 | 今の口 | 期限 | 送り直し | これから |
|---|---|---|---|---|
| `concordia` | `POST /v1/revisor/notices` (審査とマージの結果。`event`・`repository`・`prNumber` 付き。鍵を設定した C++ 版だけ) | 5 秒 | 届くまで、2 秒から 60 秒まで間を空けて。7 日で捨てる | チェーンの push に置き換えて、やめる |
| `concordia` | `POST /v1/sessions/:id/inject` (審査の完了) | 3 秒 | 無し | チェーンの push に置き換えて、やめる。Concordia の C++ 版は、この口に 404 を返す |
| `concordia` | `POST /v1/chat` (PR の作成、マージ、取り下げなど) | 3 秒 | 無し | 同じ |
| `concordia` | `POST /v1/events/release-published` | 3 秒 | 無し | `release.publish` の `announce` に残す |
| `concordia` | `GET /v1/work/conversations` (審査の材料) | `native/src/worker/review_flow.cpp` | 無し | 要るかどうかを Concordia の定義に合わせる |
| 登録テスト、`anatomia`、`augur`、`codex-security`、LLM | 子プロセス | 単位の表の上限 | 単位の試行 | 子プロセスの運び方が決まるまで、単位は Revisor の中で作る |
| 外 (GitHub、Discord) | HTTPS、git | 単位の表の上限 | 単位の試行 | `publish`、`push`、`announce` の単位に出す |

## 共通の決まり

### 認証と認可

| 口 | 今 | これから |
|---|---|---|
| `/v1/…` | loopback の相手だけ。GET は `Host` も loopback で、別サイトのページから出た物でなければ資格なし (push handoff は除く)。ほかは共通の workflow token | transport の相互認証と、サービスごとの資格。どのサービスが呼んだかを分け、定義の「使う相手」だけを通す。CLI は同じ PC の `cli` として資格を持つ |
| `/api/…`、画面のページ | 許可された `Host` と、起動ごとに変わる `x-revisor-session` | HTTPS と、利用者のログイン。それまでは今のまま。**ほかのサービスは `/api/…` を使わない** |

サービス間の相手の確かめ方は [service-link.md](./service-link.md)。画面のほうの方式は AIFormat の [service-transport.md](https://github.com/LUDIARS/AIFormat/blob/main/protocol/service-transport.md) の「未確定」が
決まるのを待つ。

### 大きさと数

| 対象 | 今 | これから |
|---|---|---|
| 要求の本文 | 64 KiB (`push-guard` は 1 MiB、`push-handoff` は 256 KiB) | 同じ値を、定義ごとの上限にする |
| 応答 | 上限なし。一覧は全件、詳細は数 MB になりうる | 一つの `data` と `result` は 256 KiB まで。超える物は件数で区切るか、分けて読む |
| 同時に進める数 | C++ 版は応答の糸が 16 本。書き込みとリリースは、提出、取り下げ、読取、マージとリリースの 4 つの列に分け、列ごとに一つずつ | 単発は 64 本まで受け、超えたら `REVISOR_BUSY`。重い仕事は受け付けた後に別の列で進める |

### エラー

今の口は、どの失敗も `{"error": "文章"}` で返し、多くは 400 になる。C++ 版は、次の失敗に `code` を足す
(`native/src/common/failure_code.hpp`。`error` の文は Node 版と同じ)。呼ぶ側は `code` を先に見て、無ければ `error` を読む。

| 今の応答の `code` | 条件 |
|---|---|
| `REVISOR_INVALID_ARGUMENT` | 取り下げ・bypass の理由が無い、値の型が違う |
| `REVISOR_FORBIDDEN` | 提出したセッションでない |
| `REVISOR_REPOSITORY_NOT_FOUND`、`REVISOR_LOCAL_PR_NOT_FOUND` | 登録されていない、PR が無い |
| `REVISOR_BASE_MISMATCH` | 登録された base と違う |
| `REVISOR_HEAD_NOT_FOUND`、`REVISOR_VERSION_CHANGED` | 提出の head か base を読めない、リリースだけが変える版の file が変わっている |
| `REVISOR_REVISION_NOT_FOUND` | 変更の一覧 (`/changes`) の `from` か `to` が、リポジトリに無い版 |
| `REVISOR_PR_NOT_OPEN`、`REVISOR_PR_ALREADY_MERGED` | もう終わっている。後のほうは、マージ済みの PR をマージしようとしたとき |
| `REVISOR_NOT_QUEUED`、`REVISOR_FAST_LANE_UNAVAILABLE` | 優先に移せない |
| `REVISOR_REVIEW_IN_PROGRESS`、`REVISOR_MERGE_IN_PROGRESS` | 審査かマージの途中 |
| `REVISOR_GATE_NOT_PASSED` | 審査を通っていない |
| `REVISOR_MESSAGE_BLOCKED` | マージの commit に載る題か本文に、公開できない語がある (その確かめができないときも) |
| `REVISOR_MERGE_CONFLICT`、`REVISOR_STALE_REVIEW` | base と衝突する、審査した後に中身か base が変わった |
| `REVISOR_SECURITY_BLOCKED`、`REVISOR_SCAN_FAILED` | マージ前の安全の走査に所見がある、走査が終わらない |
| `REVISOR_BASE_MOVED`、`REVISOR_PUSH_REJECTED` | GitHub の base が別に進んだ、push が断られた |

これからは次の `code` で分ける。`error` に秘密の値、
絶対パス、子プロセスの出力を入れない。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_UNAUTHENTICATED` | 0 | 資格を確かめられない | 認証からやり直す |
| `REVISOR_FORBIDDEN` | 0 | 使う相手でない、または対象への権限が無い | 権限を確かめる |
| `REVISOR_INVALID_ARGUMENT` | 0 | 要求の表に合わない。知らない key を含む | 要求を直す |
| `REVISOR_NOT_CONFIGURED` | 0 | 設定が済んでいない | 画面で設定する |
| `REVISOR_BUSY` | 1 | 単発の同時の数を超えた | 時間を置いて出し直す |
| `REVISOR_INTERNAL` | 1 | 保存先が使えないなど | 同じ要求を出し直す。続けば人が見る |
| `CHAIN_…` | - | [ステートフルプロセスチェーン](https://github.com/LUDIARS/AIFormat/blob/main/protocol/stateful-process-chain.md) | 同じ |

### チェーンの単位の `error.kind`

`git-unavailable`、`merge-conflict` などの語は、各定義の単位の表で決める。Revisor に共通の語は `superseded` だけで、
「新しい head か、新しい審査に置き換わった」を表す。`superseded` の結果を、今の PR の判定として扱ってはならない。
