---
type: interface
title: "ローカル PR の API"
description: "ローカル PR の提出、審査、マージ、取り下げ、一覧、詳細の API。審査とマージはチェーンで返す。"
service: revisor
domain: local-pr-lifecycle
status: draft
related:
  - ./README.md
  - ../feature/local-pr-pipeline.md
  - ../feature/pr-lifecycle.md
  - ../feature/review-gate.md
  - ../feature/review-fast-lane.md
  - ../feature/pr-list-cache.md
updated: 2026-12-30
---

# ローカル PR の API

共通の決まり (認証、版、数、エラーの形) は [README.md](./README.md) にある。審査の中身の規則は
[review-gate.md](../feature/review-gate.md)、状態の意味は [pr-lifecycle.md](../feature/pr-lifecycle.md) を正とし、ここには写さない。

## 状態の語

チェーンの `status` は「仕事が終わったか」だけを表す。審査の判定は、これまでの `checkStatus` で返す。二つを混ぜない。

| 語 | 値 | 使う所 |
|---|---|---|
| `status` (PR) | `open`、`merged`、`closed` | 一覧、詳細、`data.prStatus` |
| `checkStatus` | `queued`、`running`、`test_ok`、`action_required`、`failed` | 一覧、詳細、`data.checkStatus`。Concordia がこの 5 語をそのまま読むので、語も意味も変えない |

- 審査が最後まで進んで差し戻しになったら、根は `succeeded`、`data.checkStatus` は `action_required` とする。
- 根が `succeeded` でも、合格とは限らない。**合格と読んでよいのは、根が `succeeded`、`data.checkStatus` が `test_ok`、
  `data.headSha` が PR の今の head、の三つがそろったときだけ**とする。
- 途中の単位の結果は進み具合である。どの単位の `succeeded` も合格の代わりにしない。

## local-pr.submit

### 基本

| 項目 | 内容 |
|---|---|
| 目的 | 作業のセッションが、枝を提出して、審査の判定までを一つの仕事として受け取る |
| 口 | サービス間 transport の `0x0803` ([service-link.md](./service-link.md)、C++ 版だけ) |
| 版 | 1。`data` と単位の `result` への項目の追加は互換。`checkStatus` の語の変更は互換でない |
| 認証と認可 | サービスの資格。対象のリポジトリへの提出の権限は、Concordia が頼む前に確かめる |
| 副作用 | PR の記録を作り、待ち行列に入れ、審査の結果を保存する。自動マージの条件を満たせば base を進めて公開する |
| 使う相手 | `concordia`。`browser` と `cli` は、まだ HTTP の口を使う |
| `waitMs` | 1000 |
| `timeoutMs` | 36000000 (10 時間)。テストの束の登録値の上限 4 時間、分析と LLM と安全の走査の上限の合計 約 3 時間、自動マージ 75 分に、待ち行列の分を足した。ふだんの時間は計っていない |
| `retainMs` | 86400000。セッションが翌日に読み直すことがあるため、既定の 1 時間より長くする |
| `durable` | `true` |
| `cancel` | 今は受け付けない (`CHAIN_CANCEL_UNSUPPORTED`)。動いている審査を止める仕組みがワーカーに無いため |
| 同時に進める数 | 同じリポジトリの同じ head は一つ (二度目は今の仕事を返す)。全体は審査ワーカーの枠に従い、超えた分は `queue` で待つ |

### 要求

| 項目 | 型 | 必須 | 値域 |
|---|---|---|---|
| `repository` | 文字列 | 必須 | 登録済みの `owner/name` |
| `headRef` | 文字列 | 必須 | git の枝の名前 |
| `title` | 文字列 | 必須 | 1〜256 文字の日本語の題 |
| `body` | 文字列 | 必須 | [PR の本文の契約](../feature/pr-lifecycle.md)に従う |
| `baseRef` | 文字列 | 任意 | 登録済みの base と同じ値だけ |
| `author` | 文字列 | 任意 | 1〜100 文字。省くと `local` |
| `fastLane` | 真偽 | 任意 | 省くと `false` |
| `sessionId` | 文字列 | 任意 | 提出したセッションの Id |
| `sourceLinks` | 配列 | 任意 | 8 件まで |
| `labels`、`assignees`、`reviewers` | 文字列の配列 | 任意 | 今の検証と同じ |

### チェーンの形

```text
local-pr.submit
├─ accept                                  head と base を読み、PR を記録する
└─ review         after accept             審査 (local-pr.review と同じ形)
   ├─ queue                                枠が空くのを待つ
   ├─ workspace   after queue              複製を base へ合わせ、衝突を確かめ、head の worktree と差分を作る
   ├─ narrative   after workspace          変更の説明文 (任意)
   ├─ checks      after workspace          検査
   │  ├─ leakage                           漏洩の走査
   │  ├─ analysis    after leakage         構造の解析と gate
   │  │  ├─ head                           head の解析
   │  │  └─ baseline                       base の解析 (head と並列)
   │  ├─ tests       after leakage         登録テスト
   │  │  ├─ setup                          準備のテスト
   │  │  └─ bundle × 束の数 (上限 40) after setup   束ごとのテスト (枠の数まで並列)
   │  ├─ security    after analysis        安全の走査
   │  └─ reviewer    after tests           LLM のレビュー (要るときだけ足す)
   ├─ verdict     after checks             今の head と照合して判定を保存する
   └─ auto-merge  after verdict            自動マージ (条件を満たしたときだけ足す)
```

提出の単位:

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| `accept` | - | 必須 | `localPrId:Id, number:整数, headSha:文字列, baseSha:文字列, reused:真偽` | `head-not-found`、`version-changed` (再試行不可)、`accept-failed` (再試行可。`effect` は `unknown`)。ほかは `none` | 自分 (git の読取と DB) | 0.5 秒、上限 120 秒 |
| `review` | `accept` | 必須 | 審査の根と同じ `data` | 下の「審査の単位」 | 自分 (審査ワーカー) | 下の「審査の単位」 |

審査の単位:

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| `queue` | - | 必須 | `lane:文字列, ahead:整数` | `superseded` (再試行不可)。`none` | 自分 (待ち行列) | 空いていれば 1 秒、上限は根の期限 |
| `workspace` | `queue` | 必須 | `headSha:文字列, changedFiles:整数, scope:文字列` | `git-unavailable` (再試行可)。`none` | 自分 (審査ワーカー。マージ用の複製の clone か fetch、衝突の確認、worktree と差分) | 10 秒、上限 1200 秒 |
| `checks` | `workspace` | 必須 | なし。中身は子の `result` で読む | 子の失敗 | 自分 | 子のうち一番遅い並び |
| `checks` の子 `leakage` | - | 必須 | `findings:整数` | `scan-failed` (再試行可)。`none` | 自分 | 2 秒、上限 120 秒 |
| `checks` の子 `analysis` | `leakage` | 必須 | `gate:文字列, violations:整数` | 子の失敗 | 自分 | 子のうち長い方 |
| `analysis` の子 `head`、`baseline` | - (並列) | 必須 | `functions:整数, violations:整数` | `analysis-unavailable` (再試行可)。`none` | `anatomia` (今は CLI の子プロセス) | 1 分、上限 600 秒 |
| `narrative` | `workspace` | 任意 | `present:真偽` | `generation-unavailable` (再試行可)。`none` | 自分 (LLM) | 30 秒、上限 180 秒 |
| `checks` の子 `tests` | `leakage` | 必須 | `total:整数, passed:整数, failed:整数, skipped:整数`。数えるのは登録テストの件数 | 子の失敗 | 自分 | 子の合計 |
| `tests` の子 `setup` | - | 必須 | `total, passed, failed, skipped:整数`、`bundles?:配列` (これから走る束。`key`、テストの数 `count`、名前の先頭 5 件 `names`) | `test-aborted` (再試行可)。`none` | 自分 (Praesidium、C++ の規約と依存の検査、準備のテスト) | 1 分、上限は登録値 (最長 60 分) |
| `tests` の子 `bundle` × テストの束の数 (上限 40) | `setup` | 必須 | `status:文字列, total, passed, failed, skipped:整数`。`status` は `passed`、`failed`、`error` (時間切れや、起動できないとき)、`skipped` | `test-aborted` (再試行可)。`none` | 自分 (登録テストか `augur` の CLI) | 10 分、上限は登録値 (最長 4 時間) |
| `checks` の子 `security` | `analysis` | 必須 | `findings:整数, status:文字列` | `scan-failed` (再試行可)。`none`。走査が誤りで終わったときは `status` が `error` の結果で、審査は差し戻す | 自分 (`codex-security` の子プロセス) | 10 分、上限 30 分 |
| `checks` の子 `reviewer` | `tests` | 必須 | `reviewer:文字列, changed:真偽`。`changed` は、直した物が残ったか | `generation-unavailable` (再試行可)。`none` | 自分 (LLM。`review-plan.md` で要るときだけ足す) | 10 分、上限 60 分 |
| `verdict` | `checks` | 必須 | `checkStatus:文字列, reasons:整数` | `superseded` (再試行不可)、`store-failed` (再試行可)。`none` | 自分 (今の head との照合と保存) | 1 秒、上限 60 秒 |
| `auto-merge` | `verdict` | 任意 | `merged:真偽, reason?:文字列` | `merge-failed` (再試行可)。`none` | 自分 ([local-pr.merge](#local-prmerge)。自動マージの条件を満たしたときだけ足す) | マージと同じ、上限 75 分 |

- 深さは 5。単位の数は最大 57 (根 1、`accept` と `review`、審査の直下 6、`checks` の子 5、解析の子 2、テストの子 41)。
  自動マージの中の段は子として足さず、`auto-merge` の `result` にまとめる。
- 束は、登録テスト 1 件か、`augur` の動作ブロック 1 つである。40 を超えるときは、隣どうしを同じ単位にまとめて 40 にする。
  一つの単位の件数は、多くても 1 しか違わない。
- 束の `key` は、登録テストの名前が Id の形 (`[A-Za-z0-9][A-Za-z0-9._-]{0,95}`) ならその名前、そうでなければ `test-<番目>`、
  まとめた単位は `tests-<始め>-<終わり>` とする。どのテストが入っているかは、`setup` の `bundles` で読む。
- Praesidium か準備のテストが不合格なら、そこで差し戻し、束を足さない。
- テストの不合格と時間切れは、束の `succeeded` で `status` が `failed` か `error` になる。`test-aborted` は、テストを走らせている
  プロセスそのものが落ちたときだけである。
- `checks` の子のどれかが失敗しても、並列の兄弟は最後まで進める。差し戻しの理由を一度に返すためである。
- `verdict` より前の必須の単位が失敗したら `verdict` は `skipped` になる。このときは、根を終える前に、PR の `checkStatus` を
  `failed` として保存する。
- 自動修正 (テストの失敗を直して走らせ直す) があるときは、失敗した束を終わりにせず、直して走らせ直した後の結果で終える。
  もう合格で終わった束は、走らせ直しても変えない。`tests` の結果は、最後の試行の件数である。
- `workspace` で衝突が見つかったら、`checks` を足さず、根は `succeeded`、`data.checkStatus` は `action_required` で終わる。
- **単位は、始まった時に木へ足す。** 審査がどの段を通るか (説明文、LLM のレビュー、自動マージ、一部だけの審査) は、進むまで決まらない。
  先に見えるのは、待っている `workspace` と、`checks` が始まった後の `verdict` だけである。
- 表の `after` は、一度に全部を審査するときの順である。一部だけの審査は順が違うので、始まる時に終わっていない兄弟は `after` に書かない。
- 審査がもう終わっている head を提出したら、`review` を足さず、保存済みの判定で `succeeded` になる。
- どの単位の失敗でもない所で審査が止まったら、`checks` か根を `review-aborted` で `failed` にする。`queue` のまま
  ワーカーが居なくなったら `interrupted` とする。
- 途中の結果は案である。呼び出し元は表示にだけ使い、合格や差し戻しとして記録しない。
- **古い head の結果:** 単位の結果は、受け付けた head のものである。審査の間に head が進むか、審査をやり直したら、
  残りの単位と `verdict` を `superseded` で `failed` にし、PR の記録へ何も書かない。今の照合 (`jobId` と `headSha` の一致。
  `native/src/worker/local_reporter.cpp` の `is_current`) をそのまま使う。

### 応答とエラー

`data` は、`accept` が終わった時点から入れる。`checkStatus` は、終端までは `queued` か `running` になる。

| 項目 | 型 | 内容 |
|---|---|---|
| `localPrId` | Id | PR の Id |
| `number` | 整数 | PR の番号 |
| `headSha`、`baseSha` | 文字列 | 審査した commit |
| `prStatus` | 文字列 | `open`、`merged`、`closed` |
| `checkStatus` | 文字列 | 判定 |
| `reasons` | 文字列の配列 | 差し戻しの理由。先頭の 20 件、1 件 500 文字まで。全文は [local-pr.report.read](#local-prreportread) で読む |
| `merged` | 真偽 | 自動マージまで済んだか |

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| 共通の `code` | - | [README.md](./README.md#エラー) | 同じ |
| `REVISOR_REPOSITORY_NOT_FOUND` | 0 | `repository` が登録されていない | `repository.register` で登録する |
| `REVISOR_INVALID_ARGUMENT` | 0 | 要求の表に合わない。題と本文の決まりは HTTP の口と同じ | 要求を直す |
| `REVISOR_BASE_MISMATCH` | 0 | `baseRef` が登録と違う | 登録の base に合わせる |
| `REVISOR_FAST_LANE_UNAVAILABLE` | 0 | 優先の枠が設定されていない | `fastLane` を外す |

根の失敗は `child-failed` か `superseded` とする。`superseded` のときは、`error` と同じ封筒に入る `data.headSha` で、どの head の分かを示す。

### 状態と受け入れケース

受付、読み直し、取消、期限は
[ステートフルプロセスチェーン](https://github.com/LUDIARS/AIFormat/blob/main/protocol/stateful-process-chain.md#状態と操作)に従う。固有の行は次だけとする。

| 現在の状態 | 操作・入力 | 次の状態 | 失敗したとき | 復旧 |
|---|---|---|---|---|
| `checkStatus` が `queued`、`running` | 同じ head をもう一度提出 | 変わらない。今の仕事を返す | - | - |
| `checkStatus` が `failed`、`action_required` | [local-pr.review](#local-prreview) | `queued` | `REVISOR_PR_NOT_OPEN` | 詳細を読む |
| 審査の途中 | head が進む | 古い審査は `superseded`。新しい審査が `queued` | - | 新しい `chain` を読む |

| 入力・状況 | 期待結果 |
|---|---|
| 提出済みの、審査が終わった同じ head | 1 秒以内に、保存済みの判定で `succeeded`。push は無い |
| 審査に 40 分かかる | 1 秒で `pending`。`accept` が `succeeded` で、`localPrId` と `number` が読める。残りは push で届く |
| テストの束が一つ失敗する (テストの不合格) | その束は `succeeded` で `failed` が 1 以上。根は `succeeded`、`checkStatus` は `action_required` |
| テストを走らせているプロセスが途中で落ちる | 動いていた束は `test-aborted` で `failed`。根は `failed`、`checkStatus` は `failed` |
| 登録テストが 95 件ある | 束の単位は 40。`setup` の `bundles` に、どの単位に何件入るかが出る |
| 審査の途中で head が進む | 根は `superseded` で `failed`。PR の `checkStatus` は `test_ok` にならない |
| 別の PR のマージが進行中に提出する | `accept` は 1 秒以内に終わる。マージの錠を待つのは `workspace` だけ |
| Revisor が審査の途中で再起動する | ワーカーが続ける。呼び出し元は `ReadChain` で続きを読める。同じ `chain` で同じ要求を出し直しても、二度は提出されず、同じ単位の番号と `seq` のまま続きを読める |
| Concordia が切れて 30 分後に戻る | `ReadChain` で今の封筒を読める。`GET /v1/local-prs` の巡回は要らない |

### 切り替え

| 項目 | 内容 |
|---|---|
| 今の口 | `POST /v1/local-prs`、`POST /api/local-prs`。C++ 版は、head の確認と待ち行列への記録だけを済ませて 202 で `{pullRequest}` を返す。複製の用意と衝突の確認は審査ワーカーが先に行い、衝突なら `action_required` になる (Node 版は、どちらも済ませてから返す)。判定は `GET /v1/local-prs` を繰り返して読む |
| 今の相手 | Concordia (`native/src/pr/revisor_write.cpp`、待ちは 15 秒)、画面、CLI (`pr submit`)。Lictor は Concordia 経由で、「15 秒で時間切れ」の文を読んでいる (`cpp/src/pr_submit.cpp`) |
| 変わること | 受け付けた番号が 1 秒で返る。「結果不明、再送禁止」が無くなる (同じ `chain` で読み直せる)。判定は push で届く。完了の知らせ (`/v1/sessions/:id/inject`、`/v1/chat`) は要らなくなる |
| 並べて動かす間 | Concordia、画面、CLI の三つが移るまで今の口を残す。呼び出しが 14 日間無いことを確かめ、K.M. の了承を得て消す |

## local-pr.review

すでにある PR の審査をやり直す。形、単位、`data`、エラー、古い head の扱いは [local-pr.submit](#local-prsubmit) の `review` と同じで、
根が `local-pr-review` (単位の名前に点は使えない)、直下が `queue`〜`auto-merge` になる (深さ 4、最大 55)。違う所だけを書く。

| 項目 | 内容 |
|---|---|
| 目的 | 差し戻しや失敗の後、または止まった審査を、投げ直す |
| 口 | サービス間 transport の `0x0804` ([service-link.md](./service-link.md)、C++ 版だけ)。画面の口は下の「今の実装」 |
| 版 | 1 |
| 認証と認可 | `local-pr.submit` と同じ。`force` は `cli` だけ |
| 副作用 | 審査の結果を保存する。自動マージの条件を満たせばマージする |
| 使う相手 | `concordia`、`browser`。`cli` は、まだ HTTP の口を使う |
| `ctx` の上限 | `unitLimit` は 55 以上 (足りなければ `CHAIN_LIMIT_EXCEEDED`)。この定義の木がいちばん大きいときの数で、途中で足りなくなって、合格の審査を失敗にしないため |
| `waitMs` / `timeoutMs` / `retainMs` | 1000 / 35160000 / 86400000。期限は提出から `accept` の分を引いた |
| `durable`、`cancel` | `durable` は `true`。`cancel` は、今は受け付けない (`CHAIN_CANCEL_UNSUPPORTED`)。動いている審査を止める仕組みがワーカーに無いためで、足した時に `local-pr.submit` と同じにする |
| 同時に進める数 | 一つの PR に一つ。審査中なら `REVISOR_REVIEW_IN_PROGRESS`。`force` を付けたときだけ、今の審査を打ち切って始める |

| 要求の項目 | 型 | 必須 | 値域 |
|---|---|---|---|
| `localPrId` | Id | 必須 | `open` の PR |
| `fastLane` | 真偽 | 任意 | 省くと `false` |
| `force` | 真偽 | 任意 | 省くと `false` |
| `sessionId` | 文字列 | 任意 | 知らせる相手のセッション |

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| 共通の `code` | - | [README.md](./README.md#エラー) | 同じ |
| `REVISOR_LOCAL_PR_NOT_FOUND` | 0 | PR が無い | 一覧を読み直す |
| `REVISOR_PR_NOT_OPEN`、`REVISOR_PR_ALREADY_MERGED` | 0 | 取り下げ済み、マージ済み | 詳細を読む |
| `REVISOR_REVIEW_IN_PROGRESS` | 0 | 同じ PR の審査が動いている | 今の `chain` を読む。応答に `chain` は入らないので、`local-pr.read` の `reviewChain` を使う |
| `REVISOR_FAST_LANE_UNAVAILABLE` | 0 | 優先の枠が無い | `fastLane` を外す |
| `REVISOR_REVIEW_NOT_STARTED` | 0 | ほかの理由で始められない (git が読めないなど)。`message` に理由。サービス間 transport では error にせず、根を `review-not-started` で `failed` にする | 理由を直して、新しい `chain` で出し直す |

| 入力・状況 | 期待結果 |
|---|---|
| 変更の無い段の結果を使い回せて、1 秒以内に終わる | `succeeded` の応答一つ |
| ふつうの審査 | 1 秒で `pending`。`queue` の `ahead` で順番が読める。残りは push |
| 安全の走査が誤りで終わる | `security` は `succeeded` で `status` が `error`。`tests` の結果は残り、根は `succeeded`、`checkStatus` は `action_required` |
| ワーカーが審査の途中で落ちる | 動いていた単位は、その単位の失敗の理由で `failed`。`verdict` は `skipped`、根は `failed`、`checkStatus` は `failed` |
| head が base と衝突している | `checks` を足さず、`workspace` の後に `verdict`。根は `succeeded`、`checkStatus` は `action_required` |
| サーバーが審査の途中で再起動する | 同じ `chain` を、同じ単位の番号と `seq` のまま読める。審査はワーカーが続ける |
| `force` で打ち切る | 古い `chain` は `superseded`。新しい `chain` が始まる |

| 切り替え | 内容 |
|---|---|
| 今の口 | `POST /v1/local-prs/:id/retry`、`/force-retry`、`POST /api/local-prs/:id/retry`。202 で `{pullRequest}` |
| 今の相手 | Concordia、画面、CLI (`pr retry`、`pr retry --force`) |
| 変わること | 202 の後の巡回が無くなる。`/force-retry` は `force` に、応答は封筒になる |
| 並べて動かす間 | `local-pr.submit` と同じ |

### 今の実装 (C++ 版の画面の口)

運び方は AIFormat の [chain-carriage.md](https://github.com/LUDIARS/AIFormat/blob/main/protocol/chain-carriage.md) の HTTPS と WebSocket に従う。
どの口も、画面の印 (`x-revisor-session`) が要る。サービス間の口は、transport ができてから足す。
チェーンの持ち主は空とする。画面は利用者を区別せず、印を持つ画面はどれも、すべての PR と審査を読める。

| 口 | 内容 |
|---|---|
| `POST /api/local-prs/:id/retry` | 本文に `ctx` があれば、チェーンとして始める。`ctx` が無ければ、これまでどおり 202 で `{pullRequest}` を返す |
| `GET /api/chains/:chain/:call?afterSeq=` | 今の封筒を読む |
| `POST /api/chains/:chain/:call/cancel` | 取り消す。今は 409 で `CHAIN_CANCEL_UNSUPPORTED` |
| WebSocket `/v1/pr-events` | `chain.read` に `chain.response` で答え、続きを `chain.push` で送る。`chain.cancel` は `chain.error` (`CHAIN_CANCEL_UNSUPPORTED`)。PR の知らせ ([local-pr.events](./service.md#local-prevents)) と同じ接続を使う |
| `GET /api/local-prs/:id` | `pullRequest.reviewChain` に、動いている審査の `chain` を入れる |

- 画面が始めた審査だけでなく、提出や CLI で始まった審査も、サーバーがチェーンにする。始めていない画面も `reviewChain` から追える。
- 一つのチェーンの push は、最後に `chain.read` を送った画面だけへ届く。ほかの画面は、PR の知らせが来たときに GET で読み直す。
- `force` は画面から使えない (`CHAIN_FORBIDDEN`)。始められないときの HTTP の状態は、`REVISOR_LOCAL_PR_NOT_FOUND` が 404、
  `REVISOR_INVALID_ARGUMENT` が 400、ほかの `REVISOR_…` が 409 とする。
- 審査は別のプロセス (審査ワーカー) が行う。ワーカーは、起きたことを状態 DB の表 `review_facts` へ順に足すだけで、木は持たない。
  サーバーはその記録だけから木を作る。同じ記録からは同じ番号と `seq` の木ができるので、再起動の後も続きを読める。
- 受け付けたチェーンは表 `review_chains` に置く。終わったチェーンは `retainMs` の間、記録は最後の行から 3 日の間、残す。
- 一つの状態 DB のチェーンは、一つのサーバーだけが受け持つ。受け持つサーバーは `<状態 DB>.chains` を開いて排他の lock を持ち続け、
  最後の保存の後で離す。プロセスが落ちれば、OS が外す。このファイルは空のままで、ほかの物は開かない。
- lock を取れないサーバーは、始める `POST`、読む `GET`、取り消し、`chain.read`、`chain.cancel` を `CHAIN_UNAVAILABLE` (HTTP は 503) で断り、
  `reviewChain` を返さない。ほかの口は答える。1 秒ごとに試し、取れたら同じ `chain` の続きから受け持つ。審査はその間もワーカーが続ける。
- 審査の仕事が終わっているのに終わりの記録が無いとき (ワーカーが記録の前に落ちたとき) は、10 秒おきに 3 回確かめてから `failed` にする。
- 今の `POST …/fast-lane`、`/v1` の口、Node 版は、チェーンを返さない。

## local-pr.merge

### 基本

| 項目 | 内容 |
|---|---|
| 目的 | 人か Concordia が、審査を通った PR を base へ入れて公開し、どこまで進んだかを受け取る |
| 口 | サービス間 transport の `0x0805` ([service-link.md](./service-link.md)、C++ 版だけ) |
| 版 | 1。`error.kind` の意味の変更は互換でない |
| 認証と認可 | サービスの資格。利用者のマージの権限 (`merge_pr`) は、Concordia が頼む前に確かめる。`bypassReason` を付けられるのは `cli` だけ |
| 副作用 | base の枝を進め、GitHub へ push し、`merged` を保存し、通知を送る |
| 使う相手 | `concordia`。`browser` と `cli` は、まだ HTTP の口を使う |
| `waitMs` | 1000 |
| `timeoutMs` | 4500000 (75 分)。必須の単位の上限の合計 約 67 分に余りを足した |
| `retainMs` | 86400000。結果を翌日に確かめられるようにする |
| `durable` | `true` |
| `cancel` | `none`。公開の後に取り消しが届くと、base に入ったのに `settle` を始められない。順番の待ちは `turn` の 10 分で終わる |
| 同時に進める数 | 一つの PR に一つ (`REVISOR_MERGE_IN_PROGRESS`)。Revisor 全体で公開は一つずつで、待ちは `turn` に出る。**ほかの提出、読取は待たせない** |

### 要求

| 項目 | 型 | 必須 | 値域 |
|---|---|---|---|
| `localPrId` | Id | 必須 | `open` の PR |
| `headSha` | 文字列 | 必須 | 呼び出し元が見た head。今の head と違えば拒否する |
| `deferPush` | 真偽 | 任意 | 省くと `false`。`true` なら公開を [local-pr.publish-pending](#local-prpublish-pending) に任せる |
| `bypassReason` | 文字列 | 任意 | 審査を通さずに入れる理由。`cli` だけ。空は不可 |

### チェーンの形

```text
local-pr.merge
├─ gate                            判定と head を確かめる
├─ turn            after gate      公開の順番を待つ
├─ prepare         after turn      複製を今の base に合わせる
├─ reland          after prepare   載せ直して、審査した内容と同じか確かめる
├─ security        after reland    安全の走査 (同じ内容の結果があれば使い回す)
├─ publish         after security  push、必要なら tag と Release
├─ settle          after publish   base を進め、merged を保存する
├─ checkout-sync   after settle    元の checkout を早送りする (任意)
└─ announce        after settle    通知する (任意、checkout-sync と並列)
```

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| `gate` | - | 必須 | `headSha:文字列, bypass:真偽` | `gate-not-passed`、`merge-in-progress` (再試行不可)。`none` | 自分 (DB) | 0.1 秒、上限 5 秒 |
| `turn` | `gate` | 必須 | `waitedMs:整数` | `publication-busy` (再試行可)、`head-changed`、`pr-not-open`、`pr-already-merged` (待つ間に変わった。再試行不可)。`none` | 自分 (公開の順番の錠) | 0.1 秒、上限 600 秒 |
| `prepare` | `turn` | 必須 | `baseSha:文字列` | `git-unavailable` (再試行可)、`message-blocked` (題か本文に公開できない語がある)、`gate-not-passed` (再試行不可)。`none` | 自分 (複製の clone か fetch、版の file と秘匿語の確認) | 5 秒、上限 900 秒 |
| `reland` | `prepare` | 必須 | `preparedSha:文字列, reused:真偽` | `merge-conflict`、`stale-review` (再試行不可)、`git-unavailable` (再試行可)。`none` | 自分 (今の base へ載せ直し、審査した内容と同じかを確かめる) | 5 秒、上限 300 秒 |
| `security` | `reland` | 必須 | `findings:整数, reused:真偽` | `scan-failed` (再試行可)、`security-blocked` (再試行不可)。`none` | 自分 (`codex-security`) | 使い回せば 0 秒、上限 30 分 |
| `publish` | `security` | 必須 | `mergeCommitSha:文字列, publication:文字列, tag?:文字列` | `base-moved`、`push-rejected` (再試行可)。base を合わせ直した後は `prepare`〜`security` の理由もここに出る。`effect` は GitHub の base を読んで決め、読めなければ `unknown` | 外 (GitHub への push。`deferPush` なら送らずに記録だけ) | 5 秒、上限 360 秒 |
| `settle` | `publish` | 必須 | `prStatus:文字列` | `store-failed` (再試行可)。`publish` の効果は残る | 自分 (base を進め、`merged` を保存し、残った審査を片付ける) | 0.5 秒、上限 60 秒 |
| `checkout-sync` | `settle` | 任意 | `synced:真偽` | `checkout-dirty` (再試行不可)。`none` | 自分 (元の checkout の早送り) | 1 秒、上限 120 秒 |
| `announce` | `settle` | 任意 | `sent:真偽` | `notice-failed` (再試行可)。`none` | 外 (リポジトリの通知先) | 1 秒、上限 30 秒 |

- 深さは 2、単位の数は最大 10。
- `base-moved` は、base を合わせ直して一度だけ試し直す。その間は `publish` が `running` のまま。
- `bypassReason` があるとき (HTTP の口だけ) は、`gate` で判定を求めず、`reland` で審査した内容との照合をしない。安全の走査は行い、所見があれば止める。
  走査そのものが失敗したときだけは通す (今と同じ)。
- `publish` が終わった後は、`settle` が失敗しても push は取り消さない。`settle` の失敗は、次の起動か `local-pr.sweep` で片付ける。
- サーバが止まるときは、順番を待っているマージを `interrupted` で終え、動いているマージは終わるまで待つ。途中で落ちたときは、次の起動で
  `interrupted` になる。公開の途中だったら `local-pr.read` で確かめる。
- 途中の結果で「マージ済み」と記録してよいのは、`settle` が `succeeded` になった後だけとする。

### 応答とエラー

| 項目 | 型 | 内容 |
|---|---|---|
| `localPrId`、`number` | Id、整数 | PR |
| `prStatus` | 文字列 | `merged` か `open` |
| `mergeCommitSha` | 文字列 | 入った commit |
| `publication` | 文字列 | `published` か `deferred` |
| `checkStatus` | 文字列 | 失敗の後の判定。`merge-conflict` は `action_required`、`stale-review` は `queued` か `action_required` |

`data` は、`succeeded` と、`turn` より後で失敗したときに入れる。入れるのは、終わった後の PR の記録から読んだ値で、無い項目は省く。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| 共通の `code` | - | [README.md](./README.md#エラー) | 同じ |
| `REVISOR_LOCAL_PR_NOT_FOUND`、`REVISOR_PR_NOT_OPEN` | 0 | `local-pr.review` と同じ | 同じ |
| `REVISOR_FORBIDDEN` | 0 | 使う相手でない、`bypassReason` がある | 要求を直す |
| `REVISOR_PR_ALREADY_MERGED` | 0 | もうマージ済み | 詳細を読む |
| `REVISOR_STALE_REVIEW` | 0 | `headSha` が今の head と違う | 詳細を読み直して、判定を確かめる |
| `REVISOR_MERGE_IN_PROGRESS` | 0 | 同じ PR のマージが動いている | 今の `chain` を読む |

根の失敗は `child-failed`。理由は、失敗した単位の `error.kind` で読む。文章では分けない。

### 状態と受け入れケース

| 現在の状態 | 操作・入力 | 次の状態 | 失敗したとき | 復旧 |
|---|---|---|---|---|
| `open` で `test_ok` | マージ | `merged` | `merge-conflict` なら `action_required` | 枝を直して提出し直す |
| `open` で `test_ok` | マージの途中で base が進む | 載せ直して続ける | 二度続けば `base-moved` | もう一度マージする |
| `open` で `test_ok` | 審査した内容と違うと分かる | `queued` (自動で審査し直す。同じ head で 2 回まで) | 3 回目は `action_required` | 人が見る |
| `merged` で `deferred` | `local-pr.publish-pending` | `published` | `deferred` のまま | もう一度送る |

| 入力・状況 | 期待結果 |
|---|---|
| 準備済みで、安全の走査を使い回せる | 1 秒以内なら `succeeded` の応答一つ。超えたら `pending` の後に push |
| 安全の走査に 12 分かかる | 1 秒で `pending`。`security` が `running`。12 分後に push で `merged`。その間、提出と一覧は待たされない |
| `reland` で衝突 | `reland` は `merge-conflict`、`security` 以降は `skipped`、根は `failed`。PR は `action_required` |
| push の途中で切断 | Revisor が GitHub の base を読む。読めなければ `publish` の `effect` は `unknown`。読んで分かれば、終端までに `published` か、`effect` が `none` の失敗に決まる |
| 通知だけ失敗 | `announce` は `failed`、根は `succeeded` |
| マージの途中で Concordia が再起動 | `ReadChain` で終端を読める。もう一度マージを頼まなくてよい |

### 切り替え

| 項目 | 内容 |
|---|---|
| 今の口 | `POST /v1/local-prs/:id/merge`、`/bypass-merge`、`POST /api/local-prs/:id/merge`。全部終わるまで答えない。失敗はどれも 400 の文字列 |
| 今の相手 | Concordia (180 秒で打ち切り。`revisor_write.hpp`)、画面、CLI (60 分待つ) |
| 変わること | `headSha` が必須になる。1 秒で答える。衝突、古い審査、push の失敗を `error.kind` で分けられる。Concordia が文章の中の `conflict` などの語を探す処理は要らなくなる |
| 並べて動かす間 | `local-pr.submit` と同じ |

## local-pr.sweep

| 項目 | 内容 |
|---|---|
| 目的 | 合格のまま残っている PR を、設定に従ってまとめて自動マージする |
| 口 | サービス間 transport (番号は未割り当て) |
| 版 | 1 |
| 認証と認可 | `cli` だけ |
| 副作用 | `local-pr.merge` と同じ。条件が変わった PR は審査し直す |
| 使う相手 | `cli` |
| `waitMs` | 1000 |
| `timeoutMs` | 14400000 (4 時間)。1 件 75 分までのマージを順に行う。期限までに始められない分は `failed` に数えず `remaining` で返す |
| `retainMs`、`durable`、`cancel` | 3600000、`true`、`cooperative` (今のマージが終わった所で止める) |
| 同時に進める数 | 1。動いている間は `CHAIN_BUSY` |

要求: なし。

```text
local-pr.sweep
├─ select                                  合格の PR を選び、条件を確かめる
└─ merge × リポジトリの数 (上限 64) after select   リポジトリごとに順にマージする
```

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| `select` | - | 必須 | `candidates:整数, skipped:整数, requeued:整数` | `store-failed` (再試行可)。`none` | 自分 | 1 秒、上限 60 秒 |
| `merge`。`key` は登録の Id | `select` | 任意 | `attempted, merged, failed:整数` | 件ごとの失敗は `failed` に数える。単位は `failed` にしない | 自分 (`local-pr.merge` の中身) | 1 件 1 分、上限は根の期限 |

- 深さは 2、最大 66。公開の順番の錠は一つなので、並んだ `merge` も実際には一件ずつ進む。
- 応答の `data` は `attempted, merged, failed, remaining:整数`。拒否は共通の `code` と `CHAIN_BUSY` だけ。根の失敗は `child-failed`。

| 入力・状況 | 期待結果 |
|---|---|
| 対象が無い、または自動マージが切ってある | 1 秒以内に `succeeded`。どれも 0 |
| 3 件をマージする | `pending` の後、リポジトリごとの件数が push で届く |
| 1 件が衝突する | その PR は `action_required`。`failed` が 1、ほかは続き、根は `succeeded` |

| 切り替え | 内容 |
|---|---|
| 今の口 | `POST /v1/sweep`。全部終わるまで答えず `{summary:{attempted,merged,failed}}` |
| 今の相手 | CLI (`sweep`)。画面と Concordia は呼んでいない |
| 変わること | 途中の件数が見える |
| 並べて動かす間 | CLI が移るまで |

## local-pr.publish-pending

| 項目 | 内容 |
|---|---|
| 目的 | 公開を後回しにしたマージを、GitHub へ送る |
| 口 | サービス間 transport (番号は未割り当て) |
| 版 | 1 |
| 認証と認可 | `cli` だけ |
| 副作用 | GitHub へ push し、PR の `publication` を `published` にする |
| 使う相手 | `cli` |
| `waitMs` | 1000 |
| `timeoutMs` | 3600000。今の CLI の待ちと同じ |
| `retainMs`、`durable`、`cancel` | 3600000、`true`、`cooperative` (今の push が終わった所で止める) |
| 同時に進める数 | 1。動いている間は `CHAIN_BUSY` |

要求: `repository` (文字列、任意、登録済みの `owner/name`)。省くとすべて。

```text
local-pr.publish-pending
├─ turn                                    公開の順番を待つ
└─ repository × リポジトリの数 (上限 64) after turn   commit を順に送る
```

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| `turn` | - | 必須 | `waitedMs:整数` | `publication-busy` (再試行可)。`none` | 自分 | 0.1 秒、上限 600 秒 |
| `repository`。`key` は登録の Id | `turn` | 任意 | `pending, published, skipped, failed:整数` | 件ごとの失敗は `failed` に数える。push の途中で切れたら `effect` は `unknown` | 外 (GitHub) | 1 件 5 秒、上限 1 リポジトリ 20 分 |

- 深さは 2、最大 66。一つのリポジトリの中は順番を守る。前の commit が失敗したら、後ろは送らず `skipped` に数える。
- `data` は `pending, published, skipped, failed:整数` と `entries` (PR の番号と結果。200 件まで)。`REVISOR_REPOSITORY_NOT_FOUND` は `repository` が無いとき。

| 入力・状況 | 期待結果 |
|---|---|
| 送るものが無い | 1 秒以内に `succeeded`。どれも 0 |
| 10 件を送る | `pending` の後、リポジトリごとに push で届く |
| 一つのリポジトリの push が拒否される | `failed` と `skipped` に数え、ほかのリポジトリは続く。根は `succeeded` |

| 切り替え | 内容 |
|---|---|
| 今の口 | `POST /v1/publish-pending`。全部終わるまで答えない |
| 今の相手 | CLI (`publish-pending`) |
| 変わること | 途中の件数が見える。push の間も提出を受け付ける |
| 並べて動かす間 | CLI が移るまで |

## local-pr.list

| 項目 | 内容 |
|---|---|
| 目的 | 画面と Concordia が、PR の一覧を状態で絞って読む |
| 口 | サービス間 transport の `0x0801` ([service-link.md](./service-link.md)、C++ 版だけ)。HTTP の口は `GET /v1/local-prs`、`GET /api/local-prs` |
| 版 | 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | なし |
| 使う相手 | `concordia`、`concordia_worker_…`、`memoria`、`augur`、`browser`、`cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `view` (`summary` か `full`、省くと `full`)、`state` (`open`、`merged`、`closed`、`all`。省くと `all`)、`updatedAfter` (Time、任意。それより後に変わった PR だけ)、`limit` (1〜200、省くと 100)、`cursor` (任意)。

応答: `items` (PR の配列。作った時刻の新しい順。`status` と `checkStatus` を必ず入れる)、`next` (続きがあれば `cursor`)。解析の結果と審査の本文は入れない。
一回分は、`limit` に届かなくても、約 256 KiB で区切る。サービス間 transport では、各 PR に、詳細と同じ `reviewBasis` と `basisInForce` も入れる。

`limit`、`cursor`、`updatedAfter` は HTTP の口に無い。HTTP の口は全件を返し、応答の大きさに上限が無い。`include=reviewReport` は [local-pr.report.read](#local-prreportread) に分ける。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_INVALID_ARGUMENT` | 0 | 値域の外 | 要求を直す |

| 入力・状況 | 期待結果 |
|---|---|
| `state=open` | `open` の PR だけを新しい順で返す |
| 1,000 件ある | 100 件と `next` を返す |
| 書き込みと同時に読む | 読んだ版と中身が食い違わない ([pr-list-cache.md](../feature/pr-list-cache.md)) |

## local-pr.read

| 項目 | 内容 |
|---|---|
| 目的 | PR 1 件の詳細を読む |
| 口 | サービス間 transport の `0x0802` ([service-link.md](./service-link.md)、C++ 版だけ)。HTTP の口は `GET /v1/local-prs/:id`、`GET /v1/local-prs/number/:n`、`GET /api/local-prs/:id` |
| 版 | 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | なし |
| 使う相手 | `concordia`、`concordia_worker_…`、`browser`、`cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `localPrId` (Id) か `number` (1 以上の整数) のどちらか一つ。

応答: PR の記録。`status`、`checkStatus`、`headSha`、`decision`、`reviewStages`、`reviewChain` (動いている審査の `chain`、無ければ省く)、
`review` (どの審査の報告かと段の結果。`attemptId`、`headSha`、`entries` に段の `id`、`kind`、`label`、`status`、`at`。報告が無ければ省く)、
`reviewReportVersion` (報告の版)。

サービス間 transport では、次の二つも必ず入れる。二つを比べると、その審査が今と同じ決まりと同じ検査で行われたかが分かる ([審査の土台の版](../feature/review-gate.md))。

| 項目 | 中身 |
|---|---|
| `reviewBasis` | 最後に始まった審査の土台。`attemptId`、`headSha`、`reviewPolicyVersion`、`testDefinitionVersion`、`reusedStages`。土台を残す前の審査なら null。引き継いだ段の版が分からなければ、その版が null |
| `basisInForce` | 今の版。`reviewPolicyVersion`、`decisionPolicyVersion`、`testDefinitionVersion` (登録の無いリポジトリでは null) |

解析の結果 (1 件で数 MB) と審査の本文は入れない。前者は `local-pr.report.read` の `part=anatomia` で読む。`reviewChain` は、HTTP では C++ 版の `GET /api/local-prs/:id` だけが返す。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_INVALID_ARGUMENT` | 0 | `localPrId` と `number` のどちらも無い、両方ある、値域の外 | 要求を直す |
| `REVISOR_LOCAL_PR_NOT_FOUND` | 0 | PR が無い | 一覧を読み直す |

| 入力・状況 | 期待結果 |
|---|---|
| ある PR | 記録を返す |
| 無い番号 | `REVISOR_LOCAL_PR_NOT_FOUND` |
| 審査の途中の PR | `checkStatus` は `running`。`reviewChain` で続きを読める |

## state.wait

| 項目 | 内容 |
|---|---|
| 目的 | 管制が、PR が変わったことを、読み続けずに知る |
| 口 | サービス間 transport の `0x080d` ([service-link.md](./service-link.md)、C++ 版だけ) |
| 番号と版 | `operation` `0x080d` (仮)、`contractVersion` 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | なし。Revisor は、待っている相手も、送った物も覚えない |
| 使う相手 | `concordia`、`concordia_worker_…` |
| `waitMs` | 11000。変わらなければ、10 秒で同じ位置を返す |
| 同時に進める数 | 4。超えたら `REVISOR_BUSY` |

要求: `epoch` (文字列) と `position` (1 以上の整数)。前の答えの物をそのまま渡す。初めは、どちらも書かない。

応答: `epoch:文字列`、`position:整数`、`resync:真偽`。中身は入れない。変わった物は `local-pr.list` と `local-pr.read` で読む。

- 位置は、PR とリポジトリの記録の版 ([pr-list-cache.md](../feature/pr-list-cache.md)) か、判定に使う設定が変わると進む。審査のワーカーや CLI のような、別のプロセスの書き込みでも進む。
- 位置の差は、変化の数ではない。約 0.5 秒の間の変化は 1 つにまとまる。
- `epoch` はサーバーが起動するたびに変わる。
- `resync` が真なら、全部を読み直す。初めて、`epoch` が違う、知らない位置、そして、決まり (審査と判定の設定、登録検査) がその位置の後で変わった時に真になる。
  決まりが変わると、PR の `updatedAt` が変わらないまま、判定や `basisInForce` が変わるためである。
- 答えを受けてから読む。逆の順にすると、間の変化を落とす。
- `updatedAfter` は「それより後」なので、同じ時刻の変化を落とさないように、少し前から読み、同じ物を捨てる。消えた PR は、全部を読み直すと分かる。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_INVALID_ARGUMENT` | 0 | 片方だけ、値域の外、知らない項目 | 要求を直す |
| `REVISOR_BUSY` | 1 | もう 4 つ待っている。または止まるところ | 間を置いて出し直す |

| 入力・状況 | 期待結果 |
|---|---|
| 待っていない間に変わった | すぐに、進んだ位置を返す |
| 10 秒変わらない | 同じ位置を返す。その時まで変わっていないことの印になる |
| 再起動の後に前の `epoch` を渡す | 新しい `epoch` と `resync` |
| リスクのしきい値を変える | 位置が進み、`resync` が真になる |

### 同じ PC だけの口 (HTTP)

同じ PC で動く Concordia のワーカーは、管制が出すトークンで管制につなぎ、Cernere に登録しない。サービス間 transport の資格を持てないので、
読むことだけを、登録も鍵も要らない HTTP の口でも受ける。C++ 版だけにある (`native/src/wire/state_http.*`)。サービス間 transport の設定とは別に、いつも開いている。

| 口 | 答え |
|---|---|
| `GET /v1/state/wait?epoch=&position=` | `state.wait` と同じ `epoch`、`position`、`resync` |
| `GET /v1/state/local-prs?view=&state=&updatedAfter=&limit=&cursor=` | `local-pr.list` と同じ `items` (`reviewBasis` と `basisInForce` を含む) と `next`。小数は、サービス間 transport と同じく文字列 |

- 受けるのは、ほかの鍵の要らない読み取りと同じ条件だけ。接続元と `Host` が同じ PC で、ほかのサイトの画面からでない `GET` ([一覧](./README.md)の「共通の決まり」)。サーバーは `127.0.0.1` だけで待つ。
- 書く口は無い。`GET` の外は、鍵が無ければ 401、有っても 404。提出、審査、マージ、取り下げ、報告の本文は、今までどおり鍵が要る別の口だけが受ける。
- 出る中身は、これまでも鍵無しで読めた `GET /v1/local-prs` と `GET /v1/local-prs/:id` の一部に、版を足した物である。
- 要求の形が違えば 400 と `REVISOR_INVALID_ARGUMENT`、4 つを超えて待つか、止まるところなら 503 と `REVISOR_BUSY`。同時に待てる 4 は、サービス間 transport の分とは別に数える。
- `epoch` は、サービス間 transport の物とは別である。片方で受けた位置を、もう片方へ渡さない (渡しても `resync` になるだけ)。

| 入力・状況 | 期待結果 |
|---|---|
| サービス間 transport を設定していない | この口は動く |
| 別の PC から、または `Host` が別の名前 | 403、または鍵を求める 401 |
| 鍵を付けた `POST /v1/state/local-prs` | 404。何も変わらない |

## local-pr.report.read

| 項目 | 内容 |
|---|---|
| 目的 | 審査の本文と解析の結果を、分けて読む |
| 口 | サービス間 transport の `0x0809` ([service-link.md](./service-link.md)。C++ 版だけ)。今は `local-pr.read` の応答と、一覧の `include=reviewReport` に入っている |
| 番号と版 | `operation` `0x0809`、`contractVersion` 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | なし |
| 使う相手 | `concordia`、`browser`、`cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `localPrId` (Id、必須)、`part` (`review` か `anatomia`、必須)、`offset` (0 以上の整数、任意)。

応答: `headSha`、`digest` (全文の SHA-256、hex 64 桁)、`text` (最大 256 KiB)、`next` (続きの `offset`、無ければ省く)。

全文は、記録の `reviewReport` か `anatomia` を JSON にした文字列。`offset` は UTF-8 の byte で数え、応答の `next` をそのまま渡す。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_LOCAL_PR_NOT_FOUND` | 0 | PR が無い | 一覧を読み直す |
| `REVISOR_INVALID_ARGUMENT` | 0 | `offset` が全文より後ろか、文字の途中 | 最初から読み直す |
| `REVISOR_REPORT_NOT_READY` | 1 | まだ本文が無い | 審査の終わりを待つ |

| 入力・状況 | 期待結果 |
|---|---|
| 3 MB の解析 | 12 回ほどに分けて読める。各回は 1 秒以内 |
| 読む間に審査し直された | `digest` が変わる (同じ head の再審査でも)。呼び出し元は最初から読み直す |

## local-pr.promote

| 項目 | 内容 |
|---|---|
| 目的 | 待っている審査を優先の枠へ移す |
| 口 | サービス間 transport の `0x080a` ([service-link.md](./service-link.md)。C++ 版だけ)。今は `POST /v1/local-prs/:id/fast-lane`、`POST /api/local-prs/:id/fast-lane` |
| 番号と版 | `operation` `0x080a`、`contractVersion` 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | 待ち行列の順番と `reviewLane` を変える |
| 使う相手 | `concordia`、`browser`、`cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `localPrId` (Id、必須)、`sessionId` (文字列、任意。提出したセッションと同じ値)。

応答: `reviewLane:文字列`。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_LOCAL_PR_NOT_FOUND` | 0 | PR が無い | 一覧を読み直す |
| `REVISOR_NOT_QUEUED` | 0 | `queued` でない | 詳細を読む |
| `REVISOR_FAST_LANE_UNAVAILABLE` | 0 | 優先の枠が無い | 待つ |
| `REVISOR_FORBIDDEN` | 0 | 提出したセッションでない | 提出したセッションから頼む |

| 入力・状況 | 期待結果 |
|---|---|
| `queued` の PR | `reviewLane` が `fast` |
| もう `fast` の PR | 同じ答え。何も変えない |
| `running` の PR | `REVISOR_NOT_QUEUED` |

## local-pr.close

| 項目 | 内容 |
|---|---|
| 目的 | マージせずに PR を終える |
| 口 | サービス間 transport の `0x080b` ([service-link.md](./service-link.md)。C++ 版だけ)。今は `POST /v1/local-prs/:id/close`、`POST /api/local-prs/:id/close` |
| 番号と版 | `operation` `0x080b`、`contractVersion` 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | `closed` と理由を保存し、通知を送る |
| 使う相手 | `concordia`、`browser`、`cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `localPrId` (Id、必須)、`reason` (文字列、**必須**、空は不可。4 KiB まで)。

応答: `prStatus:文字列`。

今の口と同じく、ほかの PR のマージの錠 (60 秒まで) と通知 (3 秒) を待ってから答える。待つ間も、ほかの操作は進む。
呼び出し元が先に諦めても取り下げは進むので、出し直しに `REVISOR_PR_NOT_OPEN` が返ったら `local-pr.read` で `closed` を確かめる。理由は必須で、無ければ `REVISOR_INVALID_ARGUMENT` で断る。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_INVALID_ARGUMENT` | 0 | 理由が無い | 理由を付ける |
| `REVISOR_LOCAL_PR_NOT_FOUND` | 0 | PR が無い | 一覧を読み直す |
| `REVISOR_PR_NOT_OPEN` | 0 | もう終わっている | 詳細を読む |
| `REVISOR_REVIEW_IN_PROGRESS`、`REVISOR_MERGE_IN_PROGRESS` | 0 | 審査かマージの途中 | 終わりを待つか、審査を取り消す |

| 入力・状況 | 期待結果 |
|---|---|
| `open` で審査中でない PR | `closed` |
| 理由が無い | `REVISOR_INVALID_ARGUMENT` |
| マージの途中 | `REVISOR_MERGE_IN_PROGRESS`。`closed` にしない |

## local-pr.bypass-review.record

| 項目 | 内容 |
|---|---|
| 目的 | 審査を通さずに入れた PR を、後から見直したことを記録する |
| 口 | サービス間 transport (番号は未割り当て)。今は `POST /v1/local-prs/:id/bypass-reviewed` |
| 版 | 1 |
| 認証と認可 | `cli` だけ |
| 副作用 | `bypassMerge` に見直しの時刻とメモを足す |
| 使う相手 | `cli` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `localPrId` (Id、必須)、`note` (文字列、任意)。

応答: `reviewedAt:Time`。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_LOCAL_PR_NOT_FOUND` | 0 | PR が無い | 一覧を読み直す |
| `REVISOR_NOT_BYPASSED` | 0 | 審査を通さずに入れた PR でない | 対象を確かめる |

| 入力・状況 | 期待結果 |
|---|---|
| 審査なしで入れた PR | 記録して返す |
| ふつうにマージした PR | `REVISOR_NOT_BYPASSED` |

## local-pr.verification.record

| 項目 | 内容 |
|---|---|
| 目的 | Augur が、受理したテスト実行を PR に付ける |
| 口 | サービス間 transport の `0x080c` ([service-link.md](./service-link.md)。C++ 版だけ)。今は `POST /v1/local-prs/:id/verification` (workflow token。C++ 版だけ)、`POST /api/local-prs/:id/verification` (画面の印) |
| 番号と版 | `operation` `0x080c`、`contractVersion` 1 |
| 認証と認可 | `augur` のサービスの資格だけ |
| 副作用 | `externalVerification` を上書きする |
| 使う相手 | `augur` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: [external-verification.md](../feature/external-verification.md) の「HTTP 契約」の本文に、`localPrId` か `number` を足したもの。

応答: `recordedAt:Time, current:真偽`。

`/api` の口は、起動のたびに変わる画面用の印 (`x-revisor-session`) を求めるので、Augur からは呼べない。Augur は `/v1` の口を workflow token で呼ぶ。番号から Id を引く一覧も `GET /v1/local-prs` で読む (Augur `native/src/ledger/flag.cpp` は、まだ `/api` の口を呼んでいる)。`number` を受けるのは、Augur が番号から Id を引くために一覧を読まなくて済むようにするため。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_INVALID_ARGUMENT` | 0 | 本文が契約に合わない | 本文を直す |
| `REVISOR_LOCAL_PR_NOT_FOUND` | 0 | PR が無い | 番号を確かめる |
| `REVISOR_PR_NOT_OPEN` | 0 | `open` でない | 記録しない |
| `REVISOR_PR_ALREADY_MERGED` | 0 | もうマージ済み | 詳細を読む |
| `REVISOR_STALE_REVIEW` | 0 | `headSha` が今の head と違う | 今の head で走らせ直す |

| 入力・状況 | 期待結果 |
|---|---|
| 今の head の受理済みの実行 | 記録する。動作確認の保留が解ける |
| 古い head | `REVISOR_STALE_REVIEW`。記録しない |
| 同じ `runId` を二度送る | 同じ中身なら同じ答え。`recordedAt` も変わらない |

## local-pr.files.list

| 項目 | 内容 |
|---|---|
| 目的 | 画面が、変わったファイルの一覧を見せる |
| 口 | HTTPS (画面)。今は `GET /api/local-prs/:id/files`。チェーン (HTTPS と WebSocket) |
| 版 | 1 |
| 認証と認可 | 画面の共通の決まり |
| 副作用 | なし |
| 使う相手 | `browser` |
| `waitMs` / `timeoutMs` / `retainMs` | 1000 / 120000 / 600000。期限は git の一回の上限 |
| `durable`、`cancel` | `false`、`cooperative` |
| 同時に進める数 | 4。超えたら `CHAIN_BUSY` |

要求: `localPrId` (Id、必須)。

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| 根 | - | 必須 | 下の `data` | `git-unavailable` (再試行可)。`none` | 自分 (git) | 0.3 秒、上限 120 秒 |

深さは 1、単位は根だけ。`data` は `files:{path, status, additions, deletions}[]` (1,000 件まで) と `truncated:真偽`。拒否は `REVISOR_LOCAL_PR_NOT_FOUND` と `REVISOR_INVALID_ARGUMENT`。

| 入力・状況 | 期待結果 |
|---|---|
| 小さい差分 | 1 秒以内に `succeeded` |
| 大きいリポジトリで 5 秒かかる | `pending` の後に push |
| git が失敗する | 根は `git-unavailable` で `failed` |

## local-pr.diff.read

| 項目 | 内容 |
|---|---|
| 目的 | 画面が、一つのファイルの差分を見せる |
| 口 | HTTPS (画面)。今は `GET /api/local-prs/:id/diff?path=`。チェーン (HTTPS と WebSocket) |
| 版 | 1 |
| 認証と認可 | 画面の共通の決まり |
| 副作用 | なし |
| 使う相手 | `browser` |
| `waitMs` / `timeoutMs` / `retainMs` | 1000 / 120000 / 600000。期限は git の一回の上限 |
| `durable`、`cancel` | `false`、`cooperative` |
| 同時に進める数 | 4。超えたら `CHAIN_BUSY` |

要求: `localPrId` (Id、必須)、`path` (文字列、必須、差分の中のパスだけ)。

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| 根 | - | 必須 | 下の `data` | `git-unavailable` (再試行可)。`none` | 自分 (git) | 0.2 秒、上限 120 秒 |

深さは 1、単位は根だけ。`data` は `path:文字列, text:文字列` (最大 256 KiB)、`truncated:真偽`。拒否は `REVISOR_LOCAL_PR_NOT_FOUND` と `REVISOR_INVALID_ARGUMENT`。

| 入力・状況 | 期待結果 |
|---|---|
| 差分の中のパス | 1 秒以内に `succeeded` |
| git が遅い | `pending` の後に push |
| 差分に無いパス | `REVISOR_INVALID_ARGUMENT` |
| git が失敗する | 根は `git-unavailable` で `failed` |
