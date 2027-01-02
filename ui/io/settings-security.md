# 安全の確かめの設定 (`settings-security`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#settings-security`。Revisor 自身の画面でだけ開ける

必須パーツ:

- `set-security`: どの重さで止め、いくらまで使うかを決めます。

## 読む

### `settings.get`

審査の設定。段は `read`。使うパーツ: `set-security`

今の口: `GET /api/settings`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `settings.anatomiaFolder` | 文字 | 必ず |
| `settings.concordiaContextEnabled` | 真偽 | 必ず |
| `settings.fallbackReviewer` | `codex-sol` `claude-opus` | 必ず |
| `settings.securityFailOnSeverity` | `critical` `high` `medium` `low` | 必ず |
| `settings.securityMaxCostUsd` | 数 | 必ず |
| `settings.securityScanEffort` | `minimal` `low` `medium` `high` `xhigh` | 必ず |
| `settings.securityScanEnabled` | 真偽 | 必ず |
| `settings.securityScanModel` | 文字 | 必ず |
| `settings.workerCount` | 整数 | 必ず |

鍵は値を返さず、入っているかだけを返す。 断りは `error` に英語の文で返り、分けられる語が無い。

## 行う

### `settings.save`

審査の設定を変える。段は `human`。行う前に確かめる。使うパーツ: `set-security`

今の口: `PUT /api/settings`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `securityScanEnabled` | 真偽 | 任意 | 入力欄「安全の確かめを行う」 |
| `securityFailOnSeverity` | `critical` `high` `medium` `low` | 任意 | 入力欄「止める重さ」 |
| `securityScanEffort` | `minimal` `low` `medium` `high` `xhigh` | 任意 | 入力欄「考える深さ」 |
| `securityScanModel` | 文字 | 任意 | 入力欄「使う AI の名前」 |
| `securityMaxCostUsd` | 数 | 任意 | 入力欄「1 回の費用の上限 (米ドル)」 |
| `anatomiaFolder` | 文字 | 必須 | `{$reads.now.settings.anatomiaFolder}` |
| `fallbackReviewer` | `codex-sol` `claude-opus` | 必須 | `{$reads.now.settings.fallbackReviewer}` |
| `workerCount` | 整数 | 必須 | `{$reads.now.settings.workerCount}` |
| `concordiaContextEnabled` | 真偽 | 任意 | `{$reads.now.settings.concordiaContextEnabled}` |

答えの中身は使わない。行えたかどうかだけを見る。

送らない項目は今のまま。ただし `concordiaContextEnabled` `securityScanEnabled` `securityFailOnSeverity` `securityMaxCostUsd` は、送らないと初めの値に戻る。だから宣言は、画面に出さない時もこの 4 つの今の値を一緒に送る。`anatomiaFolder` `fallbackReviewer` `workerCount` は必ず要る。鍵の項目も同じ口が受けるが、ここには書かない。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#settings`
