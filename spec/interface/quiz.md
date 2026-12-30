---
type: interface
title: "クイズの API"
description: "PR と設計の理解を確かめるクイズの作成、一覧、出題、回答の API。"
service: revisor
domain: service-quiz
status: draft
related:
  - ./README.md
  - ../feature/service-quiz.md
updated: 2026-12-25
---

# クイズの API

作り方、問題の形、採点は [service-quiz.md](../feature/service-quiz.md) を正とする。今の口は、`/v1/quizzes` (資格つき) と
`/api/quizzes` (画面) に同じ六つがある。クイズの `status` (`generating`、`ready`、`failed`) は業務の状態で、チェーンの状態と混ぜない。

## quiz.generate

| 項目 | 内容 |
|---|---|
| 目的 | 定期処理が、その日のクイズと、マージした PR のクイズを作らせる |
| 口 | サービス間 transport (番号は未割り当て)。今は `POST /v1/quizzes/daily`、`/sweep`、`/:id/retry` と、同じ三つの `/api/quizzes` |
| 版 | 1 |
| 認証と認可 | 利用者のいないサービスの資格、または画面の共通の決まり |
| 副作用 | クイズを保存する。LLM を呼ぶ |
| 使う相手 | `concordia`、`browser` |
| `waitMs` / `timeoutMs` / `retainMs` | 1000 / 7200000 / 3600000。1 件の上限 約 9 分を、2 件ずつ 20 件分で 90 分。余りを足した |
| `durable`、`cancel` | `true`、`cooperative` |
| 同時に進める数 | 1。動いている間は `CHAIN_BUSY` |

要求: `mode` (`daily`、`merged`、`retry`、必須)。`daily` は `date` (`YYYY-MM-DD`、任意) と `repository` (任意)、`retry` は `quizId` (必須) を取る。

```text
quiz.generate
├─ select                          作る対象を決める
└─ quiz × 対象の数 (上限 20、並列は 2 まで) after select   一つのクイズ
   ├─ material                     題材を集める
   ├─ compose   after material     問題を作る
   └─ check     after compose      形と漏洩を確かめて保存する
```

| 単位 | `after` | 必須 | 結果 | 失敗の理由 | 実行する所 | 目安の時間 |
|---|---|---|---|---|---|---|
| `select` | - | 必須 | `created, existing:整数` | `store-failed` (再試行可)。`none` | 自分 (DB) | 0.2 秒、上限 30 秒 |
| `quiz`。`key` はクイズの Id | `select` | 任意 | `status:文字列` | 子の失敗 | 自分 | 子の合計 |
| `material` | - | 必須 | `present:真偽` | `no-material` (再試行不可)、`git-unavailable` (再試行可)。`none` | 自分 (git) | 1 秒、上限 120 秒 |
| `compose` | `material` | 必須 | なし。問題は出す前に見せない | `generation-unavailable` (再試行可)。`none` | 自分 (LLM) | 1 分、上限 360 秒 |
| `check` | `compose` | 必須 | `questions:整数` | `invalid-reply`、`leak-found` (再試行可)。`none` | 自分 | 0.1 秒、上限 30 秒 |

- 深さは 3、最大 82。対象が 20 を超えたら、残りは次の回に回し、`remaining` で返す。
- 一つ失敗しても、ほかは続ける。同じクイズの作り直しは 3 回までとする (今と同じ)。
- 今の `sweep` は、対象の数だけ同時に LLM を起こし、上限が無い (`native/src/quiz/quiz_service.cpp` の `sweep_merged`)。

応答の `data`: `ready, failed, existing, remaining:整数` と `quizIds` (Id の配列)。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| 共通の `code` | - | [README.md](./README.md#エラー) | 同じ |
| `REVISOR_QUIZ_NOT_FOUND`、`REVISOR_REPOSITORY_NOT_FOUND` | 0 | 対象が無い | 一覧を読む |
| `REVISOR_QUIZ_NOT_RETRYABLE` | 0 | `failed` でない、または 3 回試した | 人が見る |

| 入力・状況 | 期待結果 |
|---|---|
| その日の分がもうある | 1 秒以内に `succeeded`。`existing` が 1 |
| 新しく作る | 1 秒で `pending`。約 1 分後に push で `ready` |
| LLM が落ちる | その `quiz` は `failed`。ほかは続き、根は `succeeded`。`failed` が 1 |
| 作る途中で Revisor が再起動 | `interrupted`。クイズの `status` は `failed`。`retry` で作り直せる |

| 切り替え | 内容 |
|---|---|
| 今の口 | 作り始めたら 202、もうあれば 200。終わりは一覧を読み直して知る |
| 今の相手 | 画面。Concordia は Node 版の定期処理だけで、C++ 版からは呼んでいない |
| 変わること | 終わりが push で届く |
| 並べて動かす間 | 画面と定期処理が移るまで |

## quiz.list

| 項目 | 内容 |
|---|---|
| 目的 | クイズの一覧と成績の要約を読む |
| 口 | サービス間 transport (番号は未割り当て)。今は `GET /v1/quizzes`、`GET /api/quizzes` |
| 版 | 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | なし |
| 使う相手 | `concordia`、`browser` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `kind` (`daily` か `merge`、任意)、`limit` (1〜200、任意)。

応答: `quizzes` (配列。問題の本文は入れない)。

固有の拒否は無い。

| 入力・状況 | 期待結果 |
|---|---|
| `limit=20` | 新しい順に 20 件 |
| `kind=other` | `REVISOR_INVALID_ARGUMENT` |

## quiz.read

| 項目 | 内容 |
|---|---|
| 目的 | 一つのクイズを出題の形で読む |
| 口 | サービス間 transport (番号は未割り当て)。今は `GET /v1/quizzes/:id`、`GET /api/quizzes/:id` |
| 版 | 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | なし |
| 使う相手 | `concordia`、`browser` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `quizId` (必須)。

応答: `status` と、`ready` のときだけ `questions`。**答えは入れない**。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_QUIZ_NOT_FOUND` | 0 | クイズが無い | 一覧を読み直す |

| 入力・状況 | 期待結果 |
|---|---|
| `generating` | `questions` は無い |
| 無い Id | `REVISOR_QUIZ_NOT_FOUND` |

## quiz.attempt.submit

| 項目 | 内容 |
|---|---|
| 目的 | 回答を送り、採点の結果を受け取る |
| 口 | サービス間 transport (番号は未割り当て)。今は `POST /v1/quizzes/:id/attempts`、`POST /api/quizzes/:id/attempts` |
| 版 | 1 |
| 認証と認可 | 一覧の「共通の決まり」 |
| 副作用 | 回答を保存する |
| 使う相手 | `concordia`、`browser` |
| `waitMs` | 1000 |
| 同時に進める数 | 一覧の「共通の決まり」 |

要求: `quizId`、`respondent` (文字列)、`answers` (0〜3 の整数を 10 個)。どれも必須。

応答: 採点の結果 (`correct` と、問題ごとの正誤と解説)。

| `code` | `retryable` | 条件 | 復旧 |
|---|---|---|---|
| `REVISOR_QUIZ_NOT_FOUND` | 0 | クイズが無い | 一覧を読み直す |
| `REVISOR_QUIZ_NOT_READY` | 1 | `ready` でない | できるまで待つ |

| 入力・状況 | 期待結果 |
|---|---|
| 10 問の回答 | 採点して返す |
| 9 問だけ | `REVISOR_INVALID_ARGUMENT`。保存しない |
| 二度目の回答 | `retake` として保存し、成績の要約には数えない |
