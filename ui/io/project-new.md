# プロジェクトを登録する (`project-new`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#project-new`。Revisor 自身の画面でだけ開ける

必須パーツ:

- `project-new`: 新しいプロジェクトを、審査できるようにします。

## 読む

### `projects.list`

登録したプロジェクトの一覧。段は `read`。使うパーツ: `test-add`

今の口: `GET /api/repositories`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `repositories` | 並び | 必ず |
| `repositories[].repository` | 文字 | 必ず |

断りは `error` に英語の文で返り、分けられる語が無い。

## 行う

### `projects.register`

プロジェクトを 1 つのテストと一緒に登録する。段は `human`。行う前に確かめる。使うパーツ: `project-new`

**Revisor (C++) に、まだ口が無い。** 今の口は、テストを組の並び (JSON) で受ける。今の画面は JSON の文をそのまま書かせている。平らな欄で 1 つ登録できる受け方が要る。 想定する口: `POST /api/repositories`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `repository` | 文字 | 必須 | 入力欄「プロジェクトの名前 (持ち主/名前)」 |
| `root_path` | 文字、1000 文字まで | 必須 | 入力欄「置いてある場所 (全部の道)」 |
| `base_ref` | 文字 | 必須 | 入力欄「土台の枝」 |
| `test_name` | 文字、100 文字まで | 必須 | 入力欄「テストの名前」 |
| `test_command` | 文字、260 文字まで | 必須 | 入力欄「動かすプログラム」 |
| `test_args` | 文字 | 必須 | 入力欄「渡す引数 (1 行に 1 つ)」 |
| `test_timeout_sec` | 整数 | 必須 | 入力欄「待つ上限 (秒)」 |

答えの中身は使わない。行えたかどうかだけを見る。

### `projects.add-test`

登録したプロジェクトにテストを足す。段は `human`。行う前に確かめる。使うパーツ: `test-add`

**Revisor (C++) に、まだ口が無い。** 今は登録をまるごと出し直す口しか無い。 想定する口: `POST /api/repositories/:repository/test-cases`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `repository` | 文字 | 必須 | 入力欄「プロジェクト」 |
| `test_name` | 文字、100 文字まで | 必須 | 入力欄「テストの名前」 |
| `test_command` | 文字、260 文字まで | 必須 | 入力欄「動かすプログラム」 |
| `test_args` | 文字 | 必須 | 入力欄「渡す引数 (1 行に 1 つ)」 |
| `test_timeout_sec` | 整数 | 必須 | 入力欄「待つ上限 (秒)」 |

答えの中身は使わない。行えたかどうかだけを見る。

## 移る先

`#projects`、`/settings`
