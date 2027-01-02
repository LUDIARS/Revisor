# クイズに答える (`quiz`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#quiz`。Revisor 自身の画面でだけ開ける

受け取る値 (`#quiz?名前=値`): `id`

必須パーツ:

- `quiz-questions`: 問題を読みます。

## 読む

### `quizzes.get`

クイズ 1 つの問題。段は `read`。使うパーツ: `quiz-questions`

今の口: `GET /api/quizzes/:id`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `quiz.questions[].category` | `design` `implementation` | 無い時がある |
| `quiz.questions[].choices` | 文字の並び | 無い時がある |
| `quiz.questions[].number` | 整数 | 無い時がある |
| `quiz.questions[].prompt` | 文字 | 無い時がある |
| `quiz.title` | 文字 | 必ず |

1 件も無い時: 「問題がまだできていません。」

答えは返らない。問題ができていない時は `questions` が付かない。 断りは `error` に英語の文で返り、分けられる語が無い。

### `quizzes.questions`

クイズの問題を、選択肢に番号を付けて読む。段は `read`。使うパーツ: `quiz-answer`

**Revisor (C++) に、まだ口が無い。** 今の答えは選択肢が文の並びで、番号を渡せない。自分が今どれを選んでいるかも返らない。 想定する口: `GET /api/quizzes/:id/questions`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `questions[].category` | `design` `implementation` | 必ず |
| `questions[].choices[].index` | 整数 | 必ず |
| `questions[].choices[].text` | 文字 | 必ず |
| `questions[].chosen` | 整数 | 無い時がある |
| `questions[].number` | 整数 | 必ず |
| `questions[].prompt` | 文字 | 必ず |

## 行う

### `quizzes.choose`

クイズの 1 問に答えを選ぶ。段は `write`。使うパーツ: `quiz-answer`

**Revisor (C++) に、まだ口が無い。** 今の口 `POST /api/quizzes/:id/attempts` は、全部の問題の答えを番号の並びで 1 度に受ける。1 問ずつ選ぶ形が無い。 想定する口: `PUT /api/quizzes/:id/draft/:number`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |
| `respondent` | 文字、80 文字まで | 必須 | `{$state.who}` |
| `number` | 整数 | 必須 | `{$up.number}` |
| `choice` | 整数 | 必須 | `{index}` |

答えの中身は使わない。行えたかどうかだけを見る。

### `quizzes.grade`

選んだ答えを採点する。段は `write`。行う前に確かめる。使うパーツ: `quiz-answer`

**Revisor (C++) に、まだ口が無い。** 今の採点 (`POST /api/quizzes/:id/attempts`) は、選んだ物と正解を番号だけで返す。選択肢の文も一緒に要る。 想定する口: `POST /api/quizzes/:id/draft/grade`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `id` | 文字 | 必須 | `{$props.id}` |
| `respondent` | 文字、80 文字まで | 必須 | `{$state.who}` |

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `result.byCategory.design.correct` | 整数 | 必ず |
| `result.byCategory.design.total` | 整数 | 必ず |
| `result.byCategory.implementation.correct` | 整数 | 必ず |
| `result.byCategory.implementation.total` | 整数 | 必ず |
| `result.correct` | 整数 | 必ず |
| `result.results[].answer_text` | 文字 | 必ず |
| `result.results[].chosen_text` | 文字 | 必ず |
| `result.results[].correct` | 真偽 | 必ず |
| `result.results[].evidence` | 文字の並び | 必ず |
| `result.results[].explanation` | 文字 | 必ず |
| `result.results[].number` | 整数 | 必ず |
| `result.retake` | 真偽 | 必ず |
| `result.total` | 整数 | 必ず |

## 移る先

`#quizzes`、`/quizzes`
