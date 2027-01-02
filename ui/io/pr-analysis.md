# PR の作りの解析 (`pr-analysis`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#pr-analysis`

受け取る値 (`#pr-analysis?名前=値`): `id`

必須パーツ:

- `pr-analysis`: 作りが前より悪くなっていないかを見ます。

## 読む

### `prs.get`

PR 1 件の、判定と審査の結果の全部。段は `read`。使うパーツ: `pr-analysis`、`pr-head`

今の口: `GET /api/local-prs/:id`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `pullRequest.anatomia` | 組 (空あり) | 無い時がある |
| `pullRequest.anatomia.architecture.changedViolations[].message` | 文字 | 無い時がある |
| `pullRequest.anatomia.architecture.changedViolations[].rule` | 文字 | 無い時がある |
| `pullRequest.anatomia.architecture.changedViolations[].severity` | 文字 | 無い時がある |
| `pullRequest.anatomia.baselineComplexityScore` | 数 (空あり) | 無い時がある |
| `pullRequest.anatomia.complexityComparison.added` | 整数 | 無い時がある |
| `pullRequest.anatomia.complexityComparison.addedMaximum` | 数 | 無い時がある |
| `pullRequest.anatomia.complexityComparison.compared` | 整数 | 無い時がある |
| `pullRequest.anatomia.complexityComparison.graphContextChanges` | 整数 | 無い時がある |
| `pullRequest.anatomia.complexityComparison.mode` | 文字 | 無い時がある |
| `pullRequest.anatomia.complexityComparison.reason` | 文字 (空あり) | 無い時がある |
| `pullRequest.anatomia.complexityComparison.removed` | 整数 | 無い時がある |
| `pullRequest.anatomia.complexityScoreDelta` | 数 (空あり) | 無い時がある |
| `pullRequest.anatomia.domain.hasTargetDomain` | 真偽 | 無い時がある |
| `pullRequest.anatomia.quality.changedOrphans[].file` | 文字 | 無い時がある |
| `pullRequest.anatomia.quality.changedOrphans[].line` | 整数 | 無い時がある |
| `pullRequest.anatomia.quality.changedOrphans[].name` | 文字 | 無い時がある |
| `pullRequest.anatomia.quality.complexity.score` | 数 | 無い時がある |
| `pullRequest.checkStatus` | `queued` `running` `test_ok` `action_required` `failed` | 必ず |
| `pullRequest.decision.label` | 文字 | 必ず |
| `pullRequest.decision.tone` | `bad` `warn` `ok` `idle` | 必ず |
| `pullRequest.mergeError` | 文字 (空あり) | 無い時がある |
| `pullRequest.number` | 整数 | 必ず |
| `pullRequest.repository` | 文字 | 必ず |
| `pullRequest.status` | `open` `merged` `closed` | 必ず |
| `pullRequest.title` | 文字 | 必ず |

1 件も無い時: 「ありません。」

`reviewChain` は C++ 版だけが、審査が動いている間だけ返す。審査が終わるまでは、結果の多くが空。見つからない時は 404。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#pr`、`#pr-analysis`、`#pr-files`、`#pr-log`、`#pr-review`、`#pr-tests`、`#prs`
