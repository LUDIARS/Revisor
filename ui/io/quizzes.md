# サービスの理解を確かめるクイズ (`quizzes`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#quizzes`、メニューにある

必須パーツ:

- `quiz-list`: 今日のクイズと、まだ答えていないクイズを選びます。

## 読む

### `quizzes.list`

サービスの理解を確かめるクイズの一覧。段は `read`。使うパーツ: `quiz-list`

今の口: `GET /api/quizzes`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `quizzes[].failure` | 組 (空あり) | 必ず |
| `quizzes[].failure.code` | 文字 | 無い時がある |
| `quizzes[].failure.detail` | 文字 (空あり) | 無い時がある |
| `quizzes[].id` | 文字 | 必ず |
| `quizzes[].kind` | `daily` `merge` | 必ず |
| `quizzes[].repository` | 文字 (空あり) | 無い時がある |
| `quizzes[].results.averageCorrect` | 数 (空あり) | 必ず |
| `quizzes[].results.respondents` | 整数 | 必ず |
| `quizzes[].status` | `pending` `generating` `ready` `failed` | 必ず |
| `quizzes[].title` | 文字 | 必ず |

1 件も無い時: 「クイズはまだありません。」

断りは `error` に英語の文で返り、分けられる語が無い。

## 行う

### `quizzes.retry`

作れなかったクイズを、作り直す。段は `write`。行う前に確かめる。使うパーツ: `quiz-list`

今の口: `POST /api/quizzes/:id/retry`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{id}` |

答えの中身は使わない。行えたかどうかだけを見る。

作れなかった物だけ。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#quiz`
