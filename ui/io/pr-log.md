# PR の記録 (`pr-log`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#pr-log`

受け取る値 (`#pr-log?名前=値`): `id`

必須パーツ:

- `pr-log`: いつ何が起きて、今の状態になったかをたどります。

## 読む

### `prs.get`

PR 1 件の、判定と審査の結果の全部。段は `read`。使うパーツ: `pr-head`、`pr-log`

今の口: `GET /api/local-prs/:id`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `pullRequest.checkStatus` | `queued` `running` `test_ok` `action_required` `failed` | 必ず |
| `pullRequest.decision.label` | 文字 | 必ず |
| `pullRequest.decision.tone` | `bad` `warn` `ok` `idle` | 必ず |
| `pullRequest.lifecycleEvents[].at` | ISO 8601 の時刻 | 無い時がある |
| `pullRequest.lifecycleEvents[].event` | 文字 | 無い時がある |
| `pullRequest.lifecycleEvents[].message` | 文字 | 無い時がある |
| `pullRequest.lifecycleEvents[].tone` | 文字 | 無い時がある |
| `pullRequest.mergeError` | 文字 (空あり) | 無い時がある |
| `pullRequest.number` | 整数 | 必ず |
| `pullRequest.repository` | 文字 | 必ず |
| `pullRequest.status` | `open` `merged` `closed` | 必ず |
| `pullRequest.title` | 文字 | 必ず |

1 件も無い時: 「当てはまる記録はありません。」

`reviewChain` は C++ 版だけが、審査が動いている間だけ返す。審査が終わるまでは、結果の多くが空。見つからない時は 404。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#pr`、`#pr-analysis`、`#pr-files`、`#pr-log`、`#pr-review`、`#pr-tests`、`#prs`
