# 審査の数と費用の設定 (`settings-capacity`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#settings-capacity`。Revisor 自身の画面でだけ開ける

必須パーツ:

- `set-capacity`: 待ち時間と費用の釣り合いを決めます。

## 読む

### `settings.get`

審査の設定。段は `read`。使うパーツ: `set-capacity`

今の口: `GET /api/settings`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `settings.anatomiaFolder` | 文字 | 必ず |
| `settings.concordiaContextEnabled` | 真偽 | 必ず |
| `settings.costValidationSkipAnatomiaDomain` | 真偽 | 必ず |
| `settings.costValidationSkipGenius` | 真偽 | 必ず |
| `settings.costValidationSkipReview` | 真偽 | 必ず |
| `settings.fallbackReviewer` | `codex-sol` `claude-opus` | 必ず |
| `settings.fastLaneSlots` | 整数 | 必ず |
| `settings.securityFailOnSeverity` | `critical` `high` `medium` `low` | 必ず |
| `settings.securityMaxCostUsd` | 数 | 必ず |
| `settings.securityScanEnabled` | 真偽 | 必ず |
| `settings.workerCount` | 整数 | 必ず |

鍵は値を返さず、入っているかだけを返す。 断りは `error` に英語の文で返り、分けられる語が無い。

## 行う

### `settings.save`

審査の設定を変える。段は `human`。行う前に確かめる。使うパーツ: `set-capacity`

今の口: `PUT /api/settings`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `workerCount` | 整数 | 必須 | 入力欄「工程ごとに同時に進める数 (1 から 8)」 |
| `fastLaneSlots` | 整数 | 任意 | 入力欄「優先の枠の数 (0 から 2)」 |
| `costValidationSkipReview` | 真偽 | 任意 | 入力欄「AI の審査と自動の直しを省く」 |
| `costValidationSkipGenius` | 真偽 | 任意 | 入力欄「前に決めた事からの助言を省く」 |
| `costValidationSkipAnatomiaDomain` | 真偽 | 任意 | 入力欄「領域ごとの審査を省く」 |
| `anatomiaFolder` | 文字 | 必須 | `{$reads.now.settings.anatomiaFolder}` |
| `fallbackReviewer` | `codex-sol` `claude-opus` | 必須 | `{$reads.now.settings.fallbackReviewer}` |
| `concordiaContextEnabled` | 真偽 | 任意 | `{$reads.now.settings.concordiaContextEnabled}` |
| `securityScanEnabled` | 真偽 | 任意 | `{$reads.now.settings.securityScanEnabled}` |
| `securityFailOnSeverity` | `critical` `high` `medium` `low` | 任意 | `{$reads.now.settings.securityFailOnSeverity}` |
| `securityMaxCostUsd` | 数 | 任意 | `{$reads.now.settings.securityMaxCostUsd}` |

答えの中身は使わない。行えたかどうかだけを見る。

送らない項目は今のまま。ただし `concordiaContextEnabled` `securityScanEnabled` `securityFailOnSeverity` `securityMaxCostUsd` は、送らないと初めの値に戻る。だから宣言は、画面に出さない時もこの 4 つの今の値を一緒に送る。`anatomiaFolder` `fallbackReviewer` `workerCount` は必ず要る。鍵の項目も同じ口が受けるが、ここには書かない。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#settings`
