# 終わった PR (`prs-done`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#prs-done`

必須パーツ:

- `pr-list`: マージした物と、取り下げた物の結果を読み直します。

## 読む

### `prs.list`

審査に出した PR の一覧。判断の要る物から並ぶ。段は `read`。使うパーツ: `pr-list`

今の口: `GET /api/local-prs`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `view` | `full` `summary` | 任意 | `summary` |
| `state` | `open` `merged` `closed` `all` | 任意 | `{$props.status}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `pullRequests[].checkStatus` | `queued` `running` `test_ok` `action_required` `failed` | 必ず |
| `pullRequests[].decision.externalVerification.current` | 真偽 | 無い時がある |
| `pullRequests[].decision.label` | 文字 | 必ず |
| `pullRequests[].decision.riskBandLabel` | 文字 (空あり) | 無い時がある |
| `pullRequests[].decision.riskScore` | 数 (空あり) | 無い時がある |
| `pullRequests[].decision.state` | `needs_human` `failed` `in_review` `auto_ok` `merged` `closed` | 必ず |
| `pullRequests[].decision.tone` | `bad` `warn` `ok` `idle` | 必ず |
| `pullRequests[].id` | 文字 | 必ず |
| `pullRequests[].number` | 整数 | 必ず |
| `pullRequests[].repository` | 文字 | 必ず |
| `pullRequests[].reviewLane` | `standard` `fast` (空あり) | 無い時がある |
| `pullRequests[].title` | 文字 | 必ず |
| `pullRequests[].updatedAt` | ISO 8601 の時刻 | 必ず |

1 件も無い時: 「当てはまる PR はありません。」

並びはサーバが決めた順 (`decision.order`)。画面で並べ直さない。件数の上限は無い。`x-revisor-session` の頭書き (画面に埋めた、起動ごとの合言葉) が要る。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#pr`、`#prs`
