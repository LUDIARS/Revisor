# PR で変わったファイル (`pr-files`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#pr-files`

受け取る値 (`#pr-files?名前=値`): `id`

必須パーツ:

- `pr-files`: どこが変わったかを見て、差分を読む所を選びます。

## 読む

### `prs.get`

PR 1 件の、判定と審査の結果の全部。段は `read`。使うパーツ: `pr-head`

今の口: `GET /api/local-prs/:id`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `pullRequest.checkStatus` | `queued` `running` `test_ok` `action_required` `failed` | 必ず |
| `pullRequest.decision.label` | 文字 | 必ず |
| `pullRequest.decision.tone` | `bad` `warn` `ok` `idle` | 必ず |
| `pullRequest.mergeError` | 文字 (空あり) | 無い時がある |
| `pullRequest.number` | 整数 | 必ず |
| `pullRequest.repository` | 文字 | 必ず |
| `pullRequest.status` | `open` `merged` `closed` | 必ず |
| `pullRequest.title` | 文字 | 必ず |

`reviewChain` は C++ 版だけが、審査が動いている間だけ返す。審査が終わるまでは、結果の多くが空。見つからない時は 404。 断りは `error` に英語の文で返り、分けられる語が無い。

### `prs.files`

PR で変わったファイルの一覧。段は `read`。使うパーツ: `pr-files`

今の口: `GET /api/local-prs/:id/files`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `files[].path` | 文字 | 必ず |
| `files[].previousPath` | 文字 (空あり) | 無い時がある |
| `files[].status` | `added` `deleted` `renamed` `copied` `modified` | 必ず |

1 件も無い時: 「変わったファイルはありません。」

断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#pr`、`#pr-analysis`、`#pr-diff`、`#pr-files`、`#pr-log`、`#pr-review`、`#pr-tests`、`#prs`
