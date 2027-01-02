# PR の判断と内容 (`pr`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#pr`。Revisor 自身の画面でだけ開ける

受け取る値 (`#pr?名前=値`): `id`

必須パーツ:

- `pr-decision`: マージしてよいかを、危なさと理由から決めます。
- `pr-overview`: 何を変えた PR かを読みます。
- `pr-actions`: 決めた事を、その場で進めます。

## 読む

### `prs.get`

PR 1 件の、判定と審査の結果の全部。段は `read`。使うパーツ: `pr-actions`、`pr-decision`、`pr-head`、`pr-overview`、`pr-progress`

今の口: `GET /api/local-prs/:id`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `pullRequest.author` | 文字 (空あり) | 無い時がある |
| `pullRequest.autoMerge` | 組 (空あり) | 無い時がある |
| `pullRequest.autoMerge.merged` | 真偽 | 無い時がある |
| `pullRequest.autoMerge.reason` | 文字 | 無い時がある |
| `pullRequest.baseRef` | 文字 | 無い時がある |
| `pullRequest.body` | 文字 (空あり) | 無い時がある |
| `pullRequest.checkStatus` | `queued` `running` `test_ok` `action_required` `failed` | 必ず |
| `pullRequest.decision.autoMergeEligible` | 真偽 | 必ず |
| `pullRequest.decision.autoMergeEnabled` | 真偽 | 必ず |
| `pullRequest.decision.externalVerification.current` | 真偽 | 無い時がある |
| `pullRequest.decision.humanOverrideMergeable` | 真偽 | 必ず |
| `pullRequest.decision.label` | 文字 | 必ず |
| `pullRequest.decision.mergeable` | 真偽 | 必ず |
| `pullRequest.decision.riskBandLabel` | 文字 (空あり) | 無い時がある |
| `pullRequest.decision.riskScore` | 数 (空あり) | 無い時がある |
| `pullRequest.decision.riskThreshold` | 数 | 必ず |
| `pullRequest.decision.runtimeVerificationRequired` | 真偽 | 必ず |
| `pullRequest.decision.tone` | `bad` `warn` `ok` `idle` | 必ず |
| `pullRequest.error` | 文字 (空あり) | 無い時がある |
| `pullRequest.externalVerification` | 組 (空あり) | 無い時がある |
| `pullRequest.externalVerification.by` | 文字 | 無い時がある |
| `pullRequest.externalVerification.summary.contracts` | 組 | 無い時がある |
| `pullRequest.externalVerification.summary.contracts.covered` | 整数 | 無い時がある |
| `pullRequest.externalVerification.summary.contracts.uncovered` | 整数 | 無い時がある |
| `pullRequest.externalVerification.summary.contracts.violated` | 整数 | 無い時がある |
| `pullRequest.headRef` | 文字 | 無い時がある |
| `pullRequest.headSha` | 文字 | 無い時がある |
| `pullRequest.humanQuestion` | 文字 (空あり) | 無い時がある |
| `pullRequest.labels` | 文字の並び | 無い時がある |
| `pullRequest.mergeError` | 文字 (空あり) | 無い時がある |
| `pullRequest.mergeRisk` | 組 (空あり) | 無い時がある |
| `pullRequest.mergeRisk.factors[].code` | 文字 | 無い時がある |
| `pullRequest.mergeRisk.factors[].detail` | 文字 | 無い時がある |
| `pullRequest.mergeRisk.factors[].points` | 数 | 無い時がある |
| `pullRequest.number` | 整数 | 必ず |
| `pullRequest.reasons` | 文字の並び | 無い時がある |
| `pullRequest.repository` | 文字 | 必ず |
| `pullRequest.reusedStages` | 文字の並び | 無い時がある |
| `pullRequest.reviewChain` | 文字 | 無い時がある |
| `pullRequest.reviewLane` | `standard` `fast` (空あり) | 無い時がある |
| `pullRequest.reviewedHeadSha` | 文字 (空あり) | 無い時がある |
| `pullRequest.runtimeVerification` | 組 (空あり) | 無い時がある |
| `pullRequest.runtimeVerification.evidence` | 文字の並び | 無い時がある |
| `pullRequest.runtimeVerification.factors[].code` | 文字 | 無い時がある |
| `pullRequest.runtimeVerification.factors[].detail` | 文字 | 無い時がある |
| `pullRequest.runtimeVerification.factors[].points` | 数 | 無い時がある |
| `pullRequest.sourceLinks` | 並び | 無い時がある |
| `pullRequest.sourceLinks[].label` | 文字 | 無い時がある |
| `pullRequest.sourceLinks[].platform` | `discord` `slack` | 無い時がある |
| `pullRequest.sourceLinks[].url` | 文字 | 無い時がある |
| `pullRequest.status` | `open` `merged` `closed` | 必ず |
| `pullRequest.title` | 文字 | 必ず |
| `pullRequest.updatedAt` | ISO 8601 の時刻 | 必ず |

1 件も無い時: 「足された点はありません。」

`reviewChain` は C++ 版だけが、審査が動いている間だけ返す。審査が終わるまでは、結果の多くが空。見つからない時は 404。 断りは `error` に英語の文で返り、分けられる語が無い。

### `reviews.progress`

動いている審査の、段ごとの進み。段は `read`。使うパーツ: `review-steps`

今の口: `GET /api/chains/:chain/:call`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `chain` | 文字 | 必須 | `{$props.chain}` |
| `call` | 文字 | 必須 | `1` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `trace[].error` | 組 (空あり) | 無い時がある |
| `trace[].error.kind` | 文字 | 無い時がある |
| `trace[].finishedAt` | ISO 8601 の時刻 (空あり) | 無い時がある |
| `trace[].key` | 文字 | 無い時がある |
| `trace[].name` | 文字 | 必ず |
| `trace[].startedAt` | ISO 8601 の時刻 (空あり) | 無い時がある |
| `trace[].status` | `accepted` `running` `succeeded` `failed` `skipped` `cancelled` `timed_out` | 必ず |
| `trace[].unit` | 文字 | 必ず |

1 件も無い時: 「まだ始まっていません。」

C++ 版だけにある。Node 版は 404。`afterSeq` を渡すと、その後に変わった段だけが返る。同じ中身が WebSocket `/v1/pr-events` の `chain.read` の答え (`chain.response` `chain.push`) でも届く。断りの語は `error` ではなく `code` に入る (`CHAIN_NOT_FOUND` など)。

## 行う

### `prs.merge`

PR をマージする。段は `human`。行う前に確かめる。使うパーツ: `pr-actions`

今の口: `POST /api/local-prs/:id/merge`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

答えの中身は使わない。行えたかどうかだけを見る。

人が押した時は、`decision.mergeable` が真の物だけ通る。マージの後の公開は、できなければ後回しになる。 断りは `error` に英語の文で返り、分けられる語が無い。

### `prs.retry`

審査をはじめからやり直す。段は `human`。行う前に確かめる。使うパーツ: `pr-actions`

今の口: `POST /api/local-prs/:id/retry`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

答えの中身は使わない。行えたかどうかだけを見る。

C++ 版は、`ctx` を付けるとチェーンの封筒で答える。付けなければ、前と同じ形で答える。ここでは付けない形を書く。続きは `prs.get` の `reviewChain` で分かる。 断りは `error` に英語の文で返り、分けられる語が無い。

### `prs.fast-lane`

順番を待っている審査を、優先の枠へ移す。段は `human`。行う前に確かめる。使うパーツ: `pr-actions`

今の口: `POST /api/local-prs/:id/fast-lane`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

答えの中身は使わない。行えたかどうかだけを見る。

審査を待っている物だけ。ほかの人の審査が後ろへ下がる。 断りは `error` に英語の文で返り、分けられる語が無い。

### `prs.close`

PR をマージせずに取り下げる。段は `human`。行う前に確かめる。使うパーツ: `pr-actions`

今の口: `POST /api/local-prs/:id/close`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `reason` | 文字 | 必須 | 入力欄「取り下げる理由」 |
| `id` | 文字 | 必須 | `{$props.id}` |

答えの中身は使わない。行えたかどうかだけを見る。

理由が空だと断る。審査中とマージ中は断る。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#pr`、`#pr-analysis`、`#pr-files`、`#pr-log`、`#pr-review`、`#pr-tests`、`#prs`
