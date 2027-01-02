# PR のテスト (`pr-tests`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#pr-tests`

受け取る値 (`#pr-tests?名前=値`): `id`

必須パーツ:

- `pr-tests`: 失敗したテストと、その出力を読みます。

## 読む

### `prs.get`

PR 1 件の、判定と審査の結果の全部。段は `read`。使うパーツ: `pr-head`、`pr-tests`

今の口: `GET /api/local-prs/:id`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `pullRequest.checkStatus` | `queued` `running` `test_ok` `action_required` `failed` | 必ず |
| `pullRequest.ci[].durationMs` | 数 | 無い時がある |
| `pullRequest.ci[].exitCode` | 整数 (空あり) | 無い時がある |
| `pullRequest.ci[].name` | 文字 | 無い時がある |
| `pullRequest.ci[].output.text` | 文字 | 無い時がある |
| `pullRequest.ci[].output.truncated` | 真偽 | 無い時がある |
| `pullRequest.ci[].reason` | 文字 (空あり) | 無い時がある |
| `pullRequest.ci[].status` | `passed` `failed` `skipped` | 無い時がある |
| `pullRequest.decision.label` | 文字 | 必ず |
| `pullRequest.decision.tone` | `bad` `warn` `ok` `idle` | 必ず |
| `pullRequest.mergeError` | 文字 (空あり) | 無い時がある |
| `pullRequest.number` | 整数 | 必ず |
| `pullRequest.repository` | 文字 | 必ず |
| `pullRequest.status` | `open` `merged` `closed` | 必ず |
| `pullRequest.title` | 文字 | 必ず |

1 件も無い時: 「テストの結果はまだありません。」

`reviewChain` は C++ 版だけが、審査が動いている間だけ返す。審査が終わるまでは、結果の多くが空。見つからない時は 404。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#pr`、`#pr-analysis`、`#pr-files`、`#pr-log`、`#pr-review`、`#pr-tests`、`#prs`
