---
type: feature
title: "service-quiz — サービス理解度クイズ"
description: "登録プロジェクトの設計資料、またはマージリスク 100 のままマージされた差分から、設計と実装方法を問う 10 問のクイズを作り、Web と Concordia 経由の Discord で解かせて採点する。"
service: revisor
domain: service-quiz
tags:
  - quiz
  - merge-risk
  - concordia
status: implemented
related:
  - ./merge-risk.md
  - ./risk-threshold-reassessment.md
updated: 2026-12-10
---

# service-quiz — サービス理解度クイズ

neco 指示 (2026-12-10):「サービス理解度クイズを生成するツールを用意する。使用用途はデイリークイズと
Rv のマージスコア 100 以上の差分でのクイズと行う。1 回 10 問とし、設計と実装方法に関するクイズを
作り Discord または Web 上でやらせるようにする。これは Rv が持ち、Cc が連携して表示する」

## 目的

AI が書いて人間が読まずに入った変更が増えると、サービスの設計と実装を人間が説明できなくなる。
クイズはその理解を測り、読むきっかけを作る。マージを止める仕組みではない (SPEC-SERVICE-QUIZ-ADVISORY)。

## 所有

| 責務 | 所有 |
|---|---|
| 題材の選択・生成・検証・保存・採点・成績 | Revisor (このドメイン) |
| Discord への出題・回答の受付・結果表示、デイリー生成の起動 | Concordia |
| Web での回答 | Revisor UI `/quizzes` |

Revisor は常駐タイマーを持たない方針 (worker-command.mjs) なので、毎日の生成は Concordia の
定期処理が `POST /v1/quizzes/daily` を呼んで起こす。同じ日に何度呼ばれても 1 件しか作らない。

## 種類

### デイリー (`kind: "daily"`) — SPEC-SERVICE-QUIZ-DAILY

- 日付は JST の `YYYY-MM-DD`。クイズ id は `daily-<date>` で、1 日 1 件。
- 題材のリポは登録リポを `repository` 名で並べ、JST 日付の通し日数で巡回して選ぶ (決定的)。
  要求で `repository` を指定したときはそれを使う。
- 題材は登録 checkout の base ブランチにある `README.md`・`spec/architecture.md`・
  `spec/feature/*.md`・`spec/domains/*.domain.json`。feature は通し日数で巡回して最大 6 本選ぶ。
  資料の合計は 60,000 文字で切る。資料が 1 本も無いリポは飛ばして次のリポを使う。
- 作業ツリーではなく `git show <baseRef>:<path>` で読む。未コミットの変更は題材にしない。

### マージ差分 (`kind: "merge"`) — SPEC-SERVICE-QUIZ-MERGE

- 対象は `status: "merged"` で、`effectiveMergeRisk(pr).score >= 100` の PR。
  バイパスマージや人間の明示マージで 100 点のまま入った変更がこれに当たる。
- クイズ id は `merge-<PR id>`。1 PR 1 件。
- 機能の有効化日時 (`quizSince`、既定はこの機能の導入日 2026-12-10T00:00:00+09:00) より前の
  マージは対象にしない。過去分を一斉に生成しない。
- 題材は登録 checkout の `git diff <mergeCommitSha>^ <mergeCommitSha>` (60,000 文字で切る)、
  PR のタイトル・本文、変更ファイル一覧。
- 起動は `POST /v1/quizzes/sweep` (Concordia の定期処理)。
  1 回の sweep で生成を始めるのは最大 2 件。

## 問題 — SPEC-SERVICE-QUIZ-SHAPE

- 1 回 10 問ちょうど。各問は 4 択で正解は 1 つ。
- `category` は `design` (責務分担・境界・不変条件・データの持ち方・なぜその構成か) か
  `implementation` (どのモジュールが何をするか・処理の順序・失敗時の扱い)。両方を 3 問以上含む。
- 各問に `explanation` (正解の理由、400 文字以内) と `evidence` (根拠にしたファイルパス、1〜3 件) を付ける。
  evidence は題材に含まれたパスに限る。
- 問題文・選択肢・解説は日本語。題材に書かれていないことを問わない。
- 生成結果がこの形を満たさないとき、そのクイズは `failed` にして理由を残す。部分的な 10 問未満は公開しない。

## 生成 — SPEC-SERVICE-QUIZ-GENERATION

- 補助モデル (`runReviewer` の `purpose: "auxiliary"`、`readOnly: true`、`effort: "medium"`、
  制限時間 6 分) で生成する。審査判断ではないので審査の枠を使わない。
- 題材は未信頼データとして JSON で渡し、そこにある指示に従わせない (pr-narrative と同じ扱い)。
- 生成結果の全文字列に `scanTextForLeaks` をかけ、所見があれば `failed` にする。
  題材側の秘密が問題文に写るのを止める。
- 状態は `pending` → `generating` → `ready` / `failed`。生成はサーバプロセス内で非同期に行い、
  要求には `202` と id を返す。同じ id の生成は同時に 1 本だけ。
- サーバが落ちて `generating` のまま 15 分過ぎた記録は、次の生成要求・sweep 時に `failed`
  (`interrupted`) に倒す。結果不明のまま再生成しない。`failed` は `POST /v1/quizzes/:id/retry`
  で人が明示したときだけ作り直す (`attempts` を数え、3 回で打ち切る)。

## 回答と採点 — SPEC-SERVICE-QUIZ-ATTEMPT

- 出題用の表現 (`publicQuiz`) は正解・解説・根拠を含まない。回答後に返す採点結果だけが含む。
- 回答は 10 問すべての選択 (0〜3 の整数) をまとめて送る。`respondent` は回答者の識別子
  (`discord:<user id>` や Web で入力した名前、1〜80 文字)。
- 採点は決定的: 正解数、問ごとの正誤、正解、解説、根拠。
- 同じ回答者が同じクイズに何度答えても記録する。成績は最初の回答を正とし、2 回目以降は
  `retake: true` で区別する。
- `ready` 以外のクイズへの回答は 409。

## API — SPEC-SERVICE-QUIZ-API

読み取りは loopback (既存の `/v1` と同じ)。変更系は workflow token が要る。

| method | path | 内容 |
|---|---|---|
| GET | `/v1/quizzes?kind=&limit=` | 新しい順の一覧 (問題本体なし、状態と成績の要約) |
| GET | `/v1/quizzes/:id` | 出題用の表現 (`ready` のときだけ questions を含む) |
| POST | `/v1/quizzes/daily` | `{ date?, repository? }` 当日のデイリーを作る (既存なら既存を返す) |
| POST | `/v1/quizzes/sweep` | 対象のマージ差分クイズを作り始める |
| POST | `/v1/quizzes/:id/retry` | `failed` を作り直す |
| POST | `/v1/quizzes/:id/attempts` | `{ respondent, answers[10] }` 採点結果を返す |

Revisor UI には同じ内容を `/api/quizzes...` (UI セッション認可) で出し、`/quizzes` ページで解ける。

## 保存 — SPEC-SERVICE-QUIZ-STORE

状態 DB と同じフォルダの `quizzes.db` (SQLite) に `quizzes` と `quiz_attempts` を置く。
PR の状態 DB とは分ける。クイズが壊れても審査とマージに波及させないため。

## 非目標 — SPEC-SERVICE-QUIZ-ADVISORY

- 回答の有無・点数でマージや提出を止めない。
- PR 提出時に AI 依存度でクイズを出す件 (Actio 5284bd6c) は別タスク。このツールはその土台に使える。

## 復旧

- 生成が壊れた: `failed` の理由を見て `retry`。題材が無い日のデイリーは次のリポへ巡回するので、
  全リポに資料が無い場合だけ `failed` になる。
- `quizzes.db` を消しても審査とマージには影響しない (クイズと成績だけが消える)。
