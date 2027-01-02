# 審査の待ち行列 (`work`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#work`、メニューにある

必須パーツ:

- `work-pools`: 審査が進んでいるか、どの工程で詰まっているかを見ます。
- `work-jobs`: 自分の PR が何番目かを見ます。

## 読む

### `work.state`

審査を受け持つ働き手の、工程ごとの様子。段は `read`。使うパーツ: `work-pools`

今の口: `GET /api/review-work`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `workers.queues[].id` | 文字 | 必ず |
| `workers.queues[].label` | 文字 | 必ず |
| `workers.queues[].queued` | 並び | 無い時がある |
| `workers.queues[].queuedCount` | 整数 | 無い時がある |
| `workers.queues[].queued[].id` | 文字 | 無い時がある |
| `workers.queues[].queued[].localPrId` | 文字 (空あり) | 無い時がある |
| `workers.queues[].queued[].number` | 整数 (空あり) | 無い時がある |
| `workers.queues[].queued[].repository` | 文字 (空あり) | 無い時がある |
| `workers.queues[].queued[].reviewLane` | `standard` `fast` | 無い時がある |
| `workers.queues[].running` | 並び | 無い時がある |
| `workers.queues[].running[].id` | 文字 | 無い時がある |
| `workers.queues[].running[].localPrId` | 文字 (空あり) | 無い時がある |
| `workers.queues[].running[].number` | 整数 (空あり) | 無い時がある |
| `workers.queues[].running[].repository` | 文字 (空あり) | 無い時がある |
| `workers.queues[].workers.idle` | 整数 | 必ず |
| `workers.queues[].workers.running` | 整数 | 必ず |

1 件も無い時: 「働き手はまだ動いていません。」

`progress` は、C++ 版ではいつも空。 断りは `error` に英語の文で返り、分けられる語が無い。

### `work.jobs`

審査の順番待ちと、済んだ審査の記録。段は `read`。使うパーツ: `work-jobs`

今の口: `GET /api/jobs`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `jobs[].error` | 文字 (空あり) | 無い時がある |
| `jobs[].id` | 文字 | 必ず |
| `jobs[].localPrId` | 文字 (空あり) | 無い時がある |
| `jobs[].request.number` | 整数 (空あり) | 無い時がある |
| `jobs[].request.repository` | 文字 (空あり) | 無い時がある |
| `jobs[].reviewLane` | `standard` `fast` (空あり) | 必ず |
| `jobs[].status` | `queued` `running` `completed` `failed` | 必ず |
| `jobs[].updatedAt` | ISO 8601 の時刻 | 必ず |
| `lanes.fast` | 整数 | 必ず |
| `lanes.standard` | 整数 | 必ず |
| `queued` | 整数 | 必ず |
| `running` | 整数 | 必ず |

1 件も無い時: 「審査はありません。」

済んだ物も返り、件数の上限は無い。新しい順。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#pr`
