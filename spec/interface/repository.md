---
type: interface
title: "登録リポジトリと公開の API"
description: "リポジトリの登録と設定、変更の一覧、版の初期化、リリースの API。"
service: revisor
domain: remote-publication
status: draft
related:
  - ./README.md
  - ../feature/remote-publication.md
  - ../feature/local-workspace.md
  - ../feature/service-version.md
updated: 2026-12-25
---

# 登録リポジトリと公開の API

共通の決まりは [README.md](./README.md)、公開の規則は [remote-publication.md](../feature/remote-publication.md) を正とする。
公開 (push) は Revisor 全体で一つずつ行う。待ちは `turn` に出し、ほかの API を待たせない。

## repository.register

| 項目 | 内容 |
|---|---|
| 目的 | 人が、審査するリポジトリを登録する |
| 口 | サービス間 transport (番号は未割り当て)。今は `POST /v1/repositories`、`POST /api/repositories` |
| 版 | 1 |
| 認証と認可 | `cli` と `browser` だけ |
| 副作用 | 登録を保存し、版の file と pre-push hook を置く |
| 使う相手 | `browser`、`cli` |
| `waitMs` / `timeoutMs` / `retainMs` | 1000 / 600000 / 3600000。期限は git の上限に余りを足した |
| `durable`、`cancel` | `true`、`none` |
| 同時に進める数 | リポジトリごとに 1。超えたら `CHAIN_BUSY` |

要求: 今の検証 (`native/src/logic/local_contracts.cpp` の `validate_repository_registration`) と同じ項目。
`repository`、`rootPath` (絶対パス)、`testCases` (1〜32 件、名前は重ならない) が必須。`baseRef`、`augurBlockTimeoutMs` (最長 4 時間)、
`workflow`、`notify`、`reviewCheckout` は任意。

```text
repository.register
├─ inspect                     作業ツリーの根と base の枝を確かめる
├─ version-file after inspect  版の file を用意する
├─ hook         after inspect  pre-push hook を置く
└─ save         after hook     登録を保存する
```

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| `inspect` | - | 必須 | `baseSha:文字列` | `not-a-worktree`、`base-not-found` (再試行不可)。`none` | 自分 (git) | 0.3 秒、上限 240 秒 |
| `version-file` | `inspect` | 必須 | `created:真偽` | `checkout-dirty` (再試行不可)。`none` | 自分 | 0.2 秒、上限 120 秒 |
| `hook` | `inspect` | 必須 | `installed:真偽` | `hook-conflict` (再試行不可)。`none` | 自分 | 0.2 秒、上限 60 秒 |
| `save` | `hook` | 必須 | `repositoryId:Id` | `store-failed` (再試行可)。`hook` の効果は残る | 自分 (DB。`version-file` の終わりも待つ) | 0.1 秒、上限 60 秒 |

深さは 2、最大 5。根の失敗は `child-failed`。途中の結果で登録済みと扱わない。

応答の `data`: `repositoryId:Id, repository:文字列`。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| 共通の `code` | - | [README.md](./README.md#エラー) | 同じ |
| `REVISOR_INVALID_ARGUMENT` | 0 | 検証に合わない | 要求を直す |

| 入力・状況 | 期待結果 |
|---|---|
| 手元にある小さいリポジトリ | 1 秒以内に `succeeded` |
| git が遅い | `pending` の後に push |
| base の枝が無い | `inspect` は `base-not-found`、残りは `skipped`、根は `failed`。登録は作られない |

| 切り替え | 内容 |
|---|---|
| 今の口 | 201 で `{repository}`。git を待ってから答える |
| 今の相手 | 画面、CLI (`repo register`。60 分待つ) |
| 変わること | 遅いときも 1 秒で受け付ける。失敗の理由を `error.kind` で分ける |
| 並べて動かす間 | 画面と CLI が移るまで |

## repository.list

| 項目 | 内容 |
|---|---|
| 目的 | 登録済みのリポジトリを読む |
| 口 | サービス間 transport の `0x0808` ([service-link.md](./service-link.md)。C++ 版だけ)。今は `GET /v1/repositories`、`GET /api/repositories` |
| 番号と版 | `operation` `0x0808`、`contractVersion` 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | なし |
| 使う相手 | `concordia`、`browser`、`cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: なし。

応答: `repositories` (配列)。登録の項目と、リファクタリングの提案の要約。

固有の拒否は無い。

| 入力・状況 | 期待結果 |
|---|---|
| 登録が 0 件 | 空の配列 |
| Concordia の巡回 | 応答は 1 秒以内 |

## repository.notify.update

| 項目 | 内容 |
|---|---|
| 目的 | マージとリリースの通知先を変える |
| 口 | サービス間 transport (番号は未割り当て)。今は `PATCH /v1/repositories/:id/notify` |
| 版 | 1 |
| 認証と認可 | `cli` だけ |
| 副作用 | `notify` を上書きする |
| 使う相手 | `cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `repositoryId` (Id か `owner/name`、必須)、`notify` (`release`、`merged` ごとの通知先の配列、必須。`null` で消す)。

応答: `notify` (保存した値)。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_REPOSITORY_NOT_FOUND` | 0 | 登録が無い | `repository.list` で確かめる |

| 入力・状況 | 期待結果 |
|---|---|
| 知らない event や宛先 | `REVISOR_INVALID_ARGUMENT`。何も変えない |
| 空の配列 | その event の通知を消す |

## repository.workflow.update

| 項目 | 内容 |
|---|---|
| 目的 | 公開のやり方 (GitHub App か素の push) を変える |
| 口 | サービス間 transport (番号は未割り当て)。今は `PATCH /v1/repositories/:id/workflow` |
| 版 | 1 |
| 認証と認可 | `cli` だけ |
| 副作用 | `workflow` を上書きする |
| 使う相手 | `cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `repositoryId` (必須)、`workflow` (`revisor` か `github`、必須)。

応答: `workflow`。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_REPOSITORY_NOT_FOUND` | 0 | 登録が無い | `repository.list` で確かめる |

| 入力・状況 | 期待結果 |
|---|---|
| `github` | 次の公開から素の push になる |
| ほかの語 | `REVISOR_INVALID_ARGUMENT` |

## repository.push-guard.record

| 項目 | 内容 |
|---|---|
| 目的 | pre-push hook が、漏洩の走査の結果を残す |
| 口 | サービス間 transport (番号は未割り当て)。今は `POST /v1/repositories/:id/push-guard` (本文は 1 MiB まで) |
| 版 | 1 |
| 認証と認可 | `cli` だけ |
| 副作用 | 最後の走査の結果を上書きする |
| 使う相手 | `cli` (`guard-push`) |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `repositoryId` (必須。大文字と小文字を区別しない)、`pushGuard` (`status`、`checkedAt`、`scannedAddedLines`、`findings`、`blockedRefs`。必須)。

応答: 保存した時刻 (`recordedAt:Time`)。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_REPOSITORY_NOT_FOUND` | 0 | 登録が無い | `repository.list` で確かめる |

| 入力・状況 | 期待結果 |
|---|---|
| 走査で見つかった | 所見を保存する。push を止めるのは hook の側 |
| 保存に失敗 | hook は push を通さない |

## repository.changes.read

| 項目 | 内容 |
|---|---|
| 目的 | 前のリリースから後の変更を、リリースの文面に使える形で読む |
| 口 | サービス間 transport の `0x0807` ([service-link.md](./service-link.md)。C++ 版だけ)。今は `GET /v1/repositories/:id/changes?from&to` |
| 番号と版 | `operation` `0x0807`、`contractVersion` 1 |
| 認証と認可 | 利用者のいないサービスの資格、または画面の共通の決まり |
| 副作用 | なし |
| 使う相手 | `concordia` (デプロイの知らせの本文) |
| `waitMs` / `timeoutMs` / `retainMs` | 1000 / 120000 / 600000 |
| `durable`、`cancel` | `false`、`cooperative` |
| 同時に進める数 | 4。超えたら `CHAIN_BUSY` |

要求: `repositoryId` (必須)、`from`、`to` (git の版、任意。SHA か、タグやブランチの名前でない値は `REVISOR_INVALID_ARGUMENT`)。

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| 根 | - | 必須 | 下の `data` | `git-unavailable` (再試行可)、`revision-not-found` (再試行不可)。`none` | 自分 (git と DB) | 0.5 秒、上限 120 秒 |

深さは 1、単位は根だけ。

応答の `data`: `from, to, commits (1,000 件、128 KiB まで), pullRequests (500 件、64 KiB まで), markdown (行の切れ目で 48 KiB まで), notice, truncated:真偽`。
どれかを切ったら `truncated` が真になる。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| 共通の `code` | - | [README.md](./README.md#エラー) | 同じ |
| `REVISOR_REPOSITORY_NOT_FOUND` | 0 | 登録が無い | `repository.list` で確かめる |

| 入力・状況 | 期待結果 |
|---|---|
| 変更が 10 件 | 1 秒以内に `succeeded` |
| 履歴が長く 5 秒かかる | `pending` の後に push |
| `from` か `to` が、リポジトリに無い版 | 根は `revision-not-found` で `failed` |

| 切り替え | 内容 |
|---|---|
| 今の口 | 200 で本文。全体の錠と git を待つ |
| 今の相手 | Concordia (`native/src/deploy/runtime.cpp`) |
| 変わること | マージの途中でも読める |
| 並べて動かす間 | Concordia が移ったことを確かめてから、K.M. の了承を得て消す |

## release.state.read

| 項目 | 内容 |
|---|---|
| 目的 | 今の版と、次に出せる版を読む |
| 口 | サービス間 transport (番号は未割り当て)。今は `GET /v1/repositories/:id/release-state`、画面は `GET /api/releases` (全リポジトリ) |
| 版 | 1 |
| 認証と認可 | 利用者のいないサービスの資格、または画面の共通の決まり |
| 副作用 | なし |
| 使う相手 | `browser`、`cli` |
| `waitMs` / `timeoutMs` / `retainMs` | 1000 / 300000 / 600000 |
| `durable`、`cancel` | `false`、`cooperative` |
| 同時に進める数 | 2。超えたら `CHAIN_BUSY` |

要求: `repositoryId` (任意)。省くと、登録済みの全部。

```text
release.state.read
└─ repository × 登録の数 (上限 200、並列は 8 まで)   一つの版と未公開の数
```

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| `repository`。`key` は登録の Id | - | 任意 | `version, latestReleaseTag, nextMajor, nextMinor:文字列, unreleased:整数, workflow:文字列, githubReleaseAvailable:真偽` | `git-unavailable` (再試行可)、`checkout-missing` (再試行不可)。`none` | 自分 (git) | 0.3 秒、上限 120 秒 |

深さは 2、最大 201。一つ失敗しても、ほかは続ける。

応答の `data`: `repositories, failed:整数` と `pendingPublishes` (後回しの公開。200 件まで)。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| 共通の `code` | - | [README.md](./README.md#エラー) | 同じ |
| `REVISOR_REPOSITORY_NOT_FOUND` | 0 | 登録が無い | `repository.list` で確かめる |

| 入力・状況 | 期待結果 |
|---|---|
| 一つだけ読む | 1 秒以内に `succeeded` |
| 50 件読む | 1 秒で `pending`。読めた物から push で届く |
| checkout が一つ消えている | その行だけ `checkout-missing`。根は `succeeded` |

| 切り替え | 内容 |
|---|---|
| 今の口 | 200 で本文。全部を順に読み、全体の錠を待つ |
| 今の相手 | 画面、CLI (`version services`) |
| 変わること | 一つの遅いリポジトリが全体を止めない |
| 並べて動かす間 | 画面と CLI が移るまで |

## release.version.initialize

| 項目 | 内容 |
|---|---|
| 目的 | 版の file が無いリポジトリに、最初の版を置く |
| 口 | HTTPS (画面)。今は `POST /api/releases/:id/initialize`。チェーン (HTTPS と WebSocket) |
| 版 | 1 |
| 認証と認可 | 画面の共通の決まり |
| 副作用 | 手元の base に commit を一つ作る。**GitHub へは送らない** |
| 使う相手 | `browser` |
| `waitMs` / `timeoutMs` / `retainMs` | 1000 / 900000 / 3600000 |
| `durable`、`cancel` | `true`、`none` |
| 同時に進める数 | 公開と同じ順番待ち (`turn`) |

要求: `repositoryId` (必須)、`version` (`MAJOR.MINOR.PATCH`、必須)、`confirm` (`true` だけ、必須)。

```text
release.version.initialize
├─ turn                       公開の順番を待つ
├─ commit      after turn     版の file を commit する
└─ base-sync   after commit   マージ用の複製の base を合わせる
```

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| `turn` | - | 必須 | `waitedMs:整数` | `publication-busy` (再試行可)。`none` | 自分 | 0.1 秒、上限 600 秒 |
| `commit` | `turn` | 必須 | `commitSha:文字列` | `checkout-dirty`、`already-initialized` (再試行不可)。`none` | 自分 (git) | 0.5 秒、上限 120 秒 |
| `base-sync` | `commit` | 必須 | `baseSha:文字列` | `git-unavailable` (再試行可)。`commit` の効果は残る | 自分 (git) | 0.5 秒、上限 120 秒 |

深さは 2、最大 4。

応答の `data`: `version, commitSha:文字列`。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| 共通の `code` | - | [README.md](./README.md#エラー) | 同じ |
| `REVISOR_REPOSITORY_NOT_FOUND` | 0 | 登録が無い | `repository.list` で確かめる |
| `REVISOR_INVALID_ARGUMENT` | 0 | `confirm` が無い、版の形が違う | 要求を直す |

| 入力・状況 | 期待結果 |
|---|---|
| 版の無いリポジトリ | 1 秒以内に `succeeded` |
| マージの途中 | `pending`。`turn` が `running`。順番が来たら進み、push で終わる |
| 変更が残っている checkout | `commit` は `checkout-dirty`。何も残らない |

| 切り替え | 内容 |
|---|---|
| 今の口 | 200 で `{project}` |
| 今の相手 | 画面だけ |
| 変わること | 待っている理由が見える |
| 並べて動かす間 | 画面が移るまで |

## release.publish

| 項目 | 内容 |
|---|---|
| 目的 | 人が、版を上げて公開する |
| 口 | サービス間 transport (番号は未割り当て)。今は `POST /v1/repositories/:id/releases`、`POST /api/releases/:id/publish` |
| 版 | 1 |
| 認証と認可 | `cli` と `browser` だけ。利用者の確認 (`confirm`) が要る |
| 副作用 | 版の commit、tag、GitHub への push、GitHub Release、通知 |
| 使う相手 | `browser`、`cli` |
| `waitMs` / `timeoutMs` / `retainMs` | 1000 / 1800000 / 86400000。期限は git と GitHub の上限の合計に余りを足した |
| `durable`、`cancel` | `true`、`cooperative` (`push` が始まった後は止めない) |
| 同時に進める数 | 公開は全体で一つずつ。待ちは `turn` |

要求: `repositoryId` (必須)、`kind` (`major` か `minor`、必須)、`expectedVersion` (今の版、必須)、`title` (1〜256 文字、必須)、`notes` (1〜60000 文字、必須)、`githubRelease` (真偽、任意)、`confirm` (`true` だけ、必須)。

```text
release.publish
├─ turn                             公開の順番を待つ
├─ check            after turn      今の版、枝、出ている tag を確かめる
├─ notes-scan       after check     文面の漏洩を調べる
├─ tag              after notes-scan   版の commit と tag を手元に作る
├─ push             after tag       base と tag をまとめて送る
├─ github-release   after push      Release を作る (頼まれたときだけ足す)
├─ record           after push      手元の版を進める
└─ announce         after push      通知する (任意)
```

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| `turn` | - | 必須 | `waitedMs:整数` | `publication-busy` (再試行可)。`none` | 自分 | 0.1 秒、上限 600 秒 |
| `check` | `turn` | 必須 | `version, nextVersion:文字列` | `version-changed`、`wrong-branch`、`tag-mismatch` (再試行不可)。`none` | 自分と外 (GitHub の tag の一覧) | 2 秒、上限 240 秒 |
| `notes-scan` | `check` | 必須 | `findings:整数` | `leak-found` (再試行不可)。`none` | 自分 | 0.1 秒、上限 30 秒 |
| `tag` | `notes-scan` | 必須 | `tag, commitSha:文字列` | `checkout-dirty` (再試行不可)。戻してから終わるので `none` | 自分 (git) | 0.5 秒、上限 120 秒 |
| `push` | `tag` | 必須 | `pushed:真偽` | `push-rejected` (再試行可)。手元の tag を戻す。途中で切れたら `effect` は `unknown` | 外 (GitHub) | 3 秒、上限 240 秒 |
| `github-release` | `push` | 必須 | `releaseUrl:文字列` | `release-failed` (再試行可)。`push` の効果は残る | 外 (GitHub の API) | 2 秒、上限 60 秒 |
| `record` | `push` | 必須 | `version:文字列` | `store-failed` (再試行可)。`push` の効果は残る | 自分 | 0.1 秒、上限 30 秒 |
| `announce` | `push` | 任意 | `sent, failed:整数` | `notice-failed` (再試行可)。`none` | 外 (通知先。Concordia の `/v1/events/release-published` を含む) | 1 秒、上限 30 秒 |

- 深さは 2、最大 9。
- 公開が済んだ境目は `push` とする。`github-release` が失敗したら、根は `failed` で、`push` の `effect` に公開済みと残る。
  やり直すときは、同じ tag が同じ commit を指していれば `push` を飛ばす。
- 今の実装は、Release の作成に失敗すると手元の版を進めずに終わる (`native/src/merge/manual_release.cpp`)。同じ `kind` で
  やり直せば続きから進むが、違う `kind` で頼むと「最新の tag と合わない」で止まる。上の木は `record` を Release と並べて、これを防ぐ。

応答の `data`: `previousVersion, version, tag, commitSha, workflow:文字列, releaseUrl?:文字列`。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| 共通の `code` | - | [README.md](./README.md#エラー) | 同じ |
| `REVISOR_REPOSITORY_NOT_FOUND` | 0 | 登録が無い | `repository.list` で確かめる |
| `REVISOR_INVALID_ARGUMENT` | 0 | 形が違う、`confirm` が無い、`github` の公開で `githubRelease` を頼んだ | 要求を直す |

| 入力・状況 | 期待結果 |
|---|---|
| 順番待ちが無い | `pending` の後、数秒で `succeeded` (push を待つので、多くは 1 秒を超える) |
| `expectedVersion` が古い | `check` は `version-changed`。何も送らない |
| push が拒否される | `push` は `push-rejected`、`record` 以降は `skipped`。手元の tag は残らない |
| 通知だけ失敗 | 根は `succeeded` |

| 切り替え | 内容 |
|---|---|
| 今の口 | 200 で `{release}`。版の食い違いは 409、ほかは 400 で、文章で分ける。画面の口は 409 を返さず、どれも 400 |
| 今の相手 | 画面、CLI (`release`) |
| 変わること | 失敗を `error.kind` で分ける。二つの口の違いが無くなる |
| 並べて動かす間 | 画面と CLI が移るまで |

## service.version.read

| 項目 | 内容 |
|---|---|
| 目的 | サービスの、動いている版、手元の版、公開した版を並べて読む |
| 口 | サービス間 transport の `0x0806` ([service-link.md](./service-link.md)。C++ 版だけ)。今は `GET /v1/service-versions?service=` |
| 番号と版 | `operation` `0x0806`、`contractVersion` 1 |
| 認証と認可 | 利用者のいないサービスの資格、または画面の共通の決まり |
| 副作用 | なし |
| 使う相手 | `concordia` |
| `waitMs` / `timeoutMs` / `retainMs` | 1000 / 30000 / 600000 |
| `durable`、`cancel` | `false`、`cooperative` |
| 同時に進める数 | 4。超えたら `CHAIN_BUSY` |

要求: `services` (サービスのコード、プロジェクトのコードかリポジトリの名前の配列、1〜32 件、必須。省略で全部とはしない。`,` は使えない)。

```text
service.version.read
└─ service × サービスの数 (上限 32、並列)   一つの版
```

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| `service`。`key` は頼まれた名前 (Id の形でなければ省く) | - | 任意 | `requested:文字列, services`。`services` は、その名前に当たるサービスの行の配列で、行は今の口の `services` から `cwd` を除いたもの | `health-unreachable` (再試行可。`result` に、分かった版を入れる)、`service-unknown` (再試行不可)。`none` | 相手の `/api/health` (`/health`) と、自分 (file) | 0.1 秒、上限 5 秒 |

深さは 2、最大 33。

応答の `data`: `services, failed:整数`。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| 共通の `code` | - | [README.md](./README.md#エラー) | 同じ |

| 入力・状況 | 期待結果 |
|---|---|
| 全部動いている | 1 秒以内に `succeeded` |
| 一つが応答しない | `pending` の後、その行だけ `health-unreachable`。根は `succeeded` |
| 知らないサービス | その行だけ `service-unknown` |

| 切り替え | 内容 |
|---|---|
| 今の口 | 200 で `{versions}`。サービスを一つずつ調べ終わるまで答えない |
| 今の相手 | Concordia (`native/src/checkouts/lock.cpp`) |
| 変わること | 応答しないサービスがあっても、ほかの答えが先に届く |
| 並べて動かす間 | Concordia が移るまで |
