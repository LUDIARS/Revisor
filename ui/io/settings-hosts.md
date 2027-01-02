# 開いてよいホスト名の設定 (`settings-hosts`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#settings-hosts`。Revisor 自身の画面でだけ開ける

必須パーツ:

- `set-hosts`: 外からこの画面を開ける名前を決めます。

## 読む

### `settings.get`

審査の設定。段は `read`。使うパーツ: `set-hosts`

今の口: `GET /api/settings`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `allowedHosts` | 文字の並び | 必ず |

鍵は値を返さず、入っているかだけを返す。 断りは `error` に英語の文で返り、分けられる語が無い。

## 行う

### `settings.hosts`

画面を開いてよいホスト名を決める。段は `human`。行う前に確かめる。使うパーツ: `set-hosts`

今の口: `PUT /api/settings/allowed-hosts`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `allowedHosts` | 文字の並び | 必須 | 入力欄「残すホスト名」 |

答えの中身は使わない。行えたかどうかだけを見る。

渡した並びが、そのまま全部になる。すぐ効く。 断りは `error` に英語の文で返り、分けられる語が無い。

### `settings.add-host`

画面を開いてよいホスト名を 1 つ足す。段は `human`。行う前に確かめる。使うパーツ: `set-hosts`

**Revisor (C++) に、まだ口が無い。** 今の口は全部をまるごと書き直すので、1 つ足すのを宣言では組み立てられない。 想定する口: `POST /api/settings/allowed-hosts`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `host` | 文字 | 必須 | 入力欄「足すホスト名」 |

答えの中身は使わない。行えたかどうかだけを見る。

## 移る先

`#settings`、`/settings`
