---
type: feature
title: "pr-lifecycle-notice — PR ライフサイクルの外向き通知"
description: "session 紐付きの local PR について、発行・審査通過・審査失敗・マージ・取り下げを Concordia の共有『報告』channel へ best-effort で公開する。Concordia が Discord egress を担うため Revisor は webhook/token を持たない。通知内容は PR メタデータと打ち切った理由のみで、差分・テスト出力・leakage 値は含めない。"
service: revisor
domain: pr-notification
tags:
  - notification
  - concordia
  - discord
  - observability
status: implemented
related:
  - ../architecture.md
  - ./crash-recovery.md
updated: 2026-12-25
---

# pr-lifecycle-notice — PR ライフサイクルの外向き通知

## 1. 問題

local PR は Revisor のダッシュボードにしか現れない。 投稿元セッションへの終局通知
(`review-completion-notice.mjs`) は 1 レビュー 1 通で、そのセッションにしか届かない。
運用者が「今どの PR が動いていて、どれが止まっているか」を知るには常時ダッシュボードを
見ている必要があった。

## 2. 責務

このドメインは **PR の状態変化を Revisor の外へ出す経路**だけを持つ。 判定は一切しない
(マージ可否は review-gate、状態遷移は state-machine の責務)。

| 関数 | 責務 |
| --- | --- |
| `pullRequestLifecycleMessage(event, pullRequest)` | state store の公開メタデータから 1 通ぶんの本文を組む。未知 event は `TypeError`。 |
| `notifyPullRequestLifecycle({event, pullRequest, baseUrl, notify})` | session 紐付きの PR だけを `報告` channel へ送る。 |
| `notifyConcordiaChat(...)` | Concordia の `POST /v1/chat` へ 1 行投稿する transport。 |
| `notifyReviewCompletion(...)` | 投稿元セッションへの終局通知 (既存)。 |

## 3. イベント

| event | 発火元 | 意味 |
| --- | --- | --- |
| `created` | `LocalPrService.submitPullRequest` | PR 発行、レビュー受付 |
| `review_passed` | `LocalPrReporter.completed` (conclusion=success) | Open / Test OK |
| `review_queued` | `LocalPrService.retryPullRequest` | 再審査のキュー投入 |
| `review_failed` | `LocalPrReporter.completed` (それ以外) / `.failed` / `#enqueue` 失敗 / 復旧不能 | 理由付きの審査失敗 |
| `merged` | `LocalPrService.mergePullRequest` | squash merge 完了 |
| `bypass_merged` | `LocalPrService.mergePullRequest` (CLI bypass) | 審査を通さない復旧マージ。後追いレビューが必要 |
| `closed` | `LocalPrService.closePullRequest` | マージせず取り下げ。必須の理由とブランチが残ることを明記 |

**審査結果とマージは別イベント。** 自動マージが審査通過の直後に走る場合でも、
`review_passed` を先に出してから `merged` を出す (`completed` は auto-merge の**前**に
審査結果を通知する)。
`review_passed` は Test OK で「テスト開始OK / マージOK」も明示し、
Concordia の TestWorkflow フォーラム側の遷移投稿と同じ可否を伝える。

**同じ状態遷移で 2 通出さない。** 復旧不能な中断レビュー
(`recoverInterruptedReviews`) は、`#enqueue` の失敗通知を `announceFailure: false` で
抑止したうえで、復旧処理自身が最終的な理由 (`Revisor restarted while ...`) で 1 通だけ
出す。 `startRevisor` 側は投稿元セッションへの終局通知だけを担当する。

## 4. session 束縛

Concordia の Discord egress は **session 紐付きの無い chat row を拒否する**ため、
`pullRequest.sessionId` が無い投稿 (CLI / スクリプト) では送信自体を行わず `false` を
返す。 DB 書き込みが受理されたことを Discord 配送と誤って報告しないため。

## 5. 内容の境界

- 含める: repository#number、タイトル (200 字まで)、head → base、マージコミット先頭
  12 文字、失敗理由 (1 件 300 字 × 最大 5 件 + 「ほか N 件」)、取り下げ理由 (300 字)
- 含めない: 差分、テスト出力、leakage の一致値、資格情報、ローカルパス、
  失敗/取り下げ理由内の private endpoint
- 失敗理由と取り下げ理由は資格情報を行単位でマスクする。失敗理由は worker の例外文
  (`git ... failed: <stderr>`、spawn の ENOENT 等) を
  受け取るので、絶対パス (`C:\...` / `/home/...`) はディレクトリ部分を落として末尾の
  名前だけ残す。 ワークステーションのホームディレクトリ名は個人情報で、Discord へ出す
  対象ではないため。 相対パスは診断に要るのでそのまま残す。
- 投稿者が自由に決められる文字列 (タイトル / ブランチ名 / 失敗理由 / 取り下げ理由) は
  埋め込み前に
  正規化する: 空白を 1 文字に畳み、`@everyone` / `@here` / `<@id>` はゼロ幅スペースで
  無害化する。 Revisor の通知が Discord の一斉メンションに使われないため。
- 失敗/取り下げ理由の loopback / RFC 1918 / `.local` URL は
  `[redacted: private endpoint]` に置き換える。公開 URL と相対パスは診断のため残す。
- 新規の取り下げは理由必須だが、必須化前の state と互換性を保つため、
  `closeReason` が無い legacy record の通知は「理由の記録はありません。」と明記する。

## 6. best-effort

catalog に Concordia が無い / Concordia が落ちている / Discord egress が無効 / 投稿が
拒否された — いずれも PR の受理・審査・マージ・取り下げを変えない。 通知は呼び出し側
(`LocalPrService.#announceLifecycle`, `LocalPrReporter.#announceReviewStatus`) で
必ず catch する。 reporter が throw するとキューは worker 失敗として扱うため、
ここで漏らすと通知障害が審査結果を変えてしまう。

Concordia の場所は Excubitor catalog が正本で、Revisor は Discord の webhook URL や
token を一切保持しない。

## 7. テスト

- `test/pr-lifecycle-notice.test.mjs`: lifecycle 本文と `closed` の warn tone、失敗理由の打ち切り、
  worker error の優先、メンション/改行の無害化、絶対パスの除去 (相対パスは保持)、
  取り下げ理由の資格情報 / private endpoint マスク、`報告` channel への送信、
  session 無しの無送信
- `test/concordia-context.test.mjs`: `POST /v1/chat` の body 形、session 無しで
  transport を呼ばないこと
- `test/local-pr-service.test.mjs`: created → merged / closed の順、復旧不能 PR が
  `review_failed` を 1 通だけ最終理由で出すこと
- `test/review-completion-notice.test.mjs`: `review_passed` → auto-merge → 終局通知の
  順序、action_required と worker 失敗の両方が `review_failed` になること、
  レビュー runner が Concordia 通知を持たない (途中経過で 2 通目を出さない) こと

> ### SPEC-COMPLETE-DISCORD-REVIEW-REPORT: attempt 単位の完全レビュー報告
>
> local PR の詳細および open 一覧は、`{version:1, attemptId, headSha, entries}` の
> `reviewReport` を任意で投影する。entry は安定した attempt 内 id で置換し、開始・段階・
> 再利用/skip・最終結果を ISO UTC 時刻と秘密情報を無害化した本文で残す。通知 event は
> identifier-only の invalidation のままとし、consumer は fresh projection を読む。

## SPEC-REVIEW-RESTART-NOTICE: 再審査の開始通知

認証された Cc の retry 要求に session_id があれば、キュー投入時に通知先 noticeSessionId を更新する。
開始・結果・ライフサイクル通知はこの宛先に送る。自動再審査と宛先を持たない操作は現在の宛先を継承し、旧レコードは提出元を使う。提出者と操作権限の判定は従来の sessionId を使う。

再審査は人手の retry だけでなく、Revisor 再起動後の復旧・審査後の差分内容の変化・
高スコア PR の自動修正からも始まる。どの経路も `LocalPrService#requeue` を通るので、
そこを唯一の通知点とし、受付が成立した時点で 1 回だけ次の 2 つを出す (neco 2026-10-03)。

- 板と `報告` channel への lifecycle `review_queued` (従来は人手の retry だけが出していた)。
- PR を出したセッションへの inject (`review-restart-notice.mjs`)。本文は PR・レーン・理由
  (`manual` / `interrupted` / `stale_content` / `risk_reassessment` を日本語で) と
  「結果は完了時に通知する」の 3 行。session_id の無い PR には送らない。

初回の受付は再審査ではないので送らない。通知は best-effort で、失敗しても再審査の受付は変えない。
完了通知 (1 レビュー 1 通の終局) はこれまでどおり別に送る。

## SPEC-CONCORDIA-NOTICES: 審査とマージの結果を Concordia へ届ける (C++ 版)

ここまでの通知は、届かなければ消える。審査とマージの結果だけは、Concordia の
`POST /v1/revisor/notices` が受け取るまで残して送り直す (`native/src/worker/concordia_notices.*`)。

- **送るもの:** マージした、審査を通った (マージはまだ)、差し戻した、審査が失敗した、の 4 つ。session の
  紐付きが無い PR も送る。文は `reviewCompletionMessage` と同じ。
  bypass のマージは審査を通っていないので、lifecycle の `bypass_merged` の本文を送る。
- **要求:** 見出し `x-hub-token` に鍵、本文は `{text, ts, event, repository, prNumber}`。`ts` は結果を
  記録した時刻 (Unix ms)。`event` は `merged` / `bypass_merged` / `failed` / `action_required` / `review_passed`
  (審査を通り、マージはまだ) で、受け手は文でなくこれで分ける。リポジトリ名か番号が Concordia の受ける形で
  ないときは、3 つとも付けず、文だけを送る。
- **書く側と送る側:** サーバとワーカーが状態 DB の表 `concordia_notices` に書き、サーバだけが 1 秒ごとに
  見て、古い順に送る。前の知らせが届くまで、次は送らない。
- **一度だけ:** 同じ審査の同じ結果は 1 行にまとまる。応答が失われて送り直したときも本文と `ts` が同じ
  なので、Concordia では 1 つの出来事になる。
- **送り直し:** 応答が無い、または 2xx 以外なら、2 秒から倍々に、60 秒を上限に間を空ける。400・413・422 は
  送り直しても通らないので捨て、記録に残す。7 日たっても届かない知らせも捨てる。
- **鍵:** `revisor config concordia-notice-token set --stdin` で、持ち主が Concordia 側と同じ値を入れる。
  Revisor は鍵を作らない。鍵が無い間は、溜めも送りもせず、これまでの通知だけを出す。サーバは起動時に
  そのことを 1 行で書く。鍵が違うとき (401) は溜めたまま送り直すので、直せば届く。
- **送らないもの:** 登録 checkout を前進させた知らせ (`checkout_published`) は無い。
  [checkout-publication.md](./checkout-publication.md) に設計があるが、Node 版にも C++ 版にも送るコードは
  無い。前進そのもの (`syncSourceCheckout`) は、どちらの版もマージの後に行う。
- **判定への影響:** 書けない、届かない、のどちらも、審査とマージの結果を変えない。影運転では書かない。

テストは `native/tests/worker/test_concordia_notices.cpp` (間の空け方、鍵の違い、捨て方) と
`native/tests/serve/concordia-notices.mjs` (Concordia の代役を止めて戻し、Revisor も再起動する)。
