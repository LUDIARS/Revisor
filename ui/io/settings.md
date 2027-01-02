# 設定 (`settings`)

<!-- node ui/tools/build.mjs が作る。手で直さない -->

開く所: `#settings`、メニューにある。Revisor 自身の画面でだけ開ける

必須パーツ:

- `set-merge`: どこまでを人に聞かずに進めるかを決めます。
- `set-keys`: 公開に要る鍵が入っているかを確かめます。

## 読む

### `settings.get`

審査の設定。段は `read`。使うパーツ: `set-keys`、`set-merge`

今の口: `GET /api/settings`

渡す物は無い。

| 受け取って使う欄 | 型 | 必ずあるか |
|---|---|---|
| `githubAppConfigured` | 真偽 | 必ず |
| `settings.anatomiaFolder` | 文字 | 必ず |
| `settings.autoMergeEnabled` | 真偽 | 必ず |
| `settings.autoMergeRequiresRuntimeVerificationClear` | 真偽 | 必ず |
| `settings.autoMergeRiskThreshold` | 整数 | 必ず |
| `settings.concordiaContextEnabled` | 真偽 | 必ず |
| `settings.fallbackReviewer` | `codex-sol` `claude-opus` | 必ず |
| `settings.securityFailOnSeverity` | `critical` `high` `medium` `low` | 必ず |
| `settings.securityMaxCostUsd` | 数 | 必ず |
| `settings.securityScanEnabled` | 真偽 | 必ず |
| `settings.workerCount` | 整数 | 必ず |
| `workflowTokenConfigured` | 真偽 | 必ず |

鍵は値を返さず、入っているかだけを返す。 断りは `error` に英語の文で返り、分けられる語が無い。

## 行う

### `settings.save`

審査の設定を変える。段は `human`。行う前に確かめる。使うパーツ: `set-merge`

今の口: `PUT /api/settings`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `autoMergeEnabled` | 真偽 | 任意 | 入力欄「審査に合格した PR を、自動でマージする」 |
| `autoMergeRiskThreshold` | 整数 | 任意 | 入力欄「自動で進めてよい危なさの上限 (0 から 100)」 |
| `autoMergeRequiresRuntimeVerificationClear` | 真偽 | 任意 | 入力欄「人の動作の確かめが要る物は、自動で進めない」 |
| `anatomiaFolder` | 文字 | 必須 | `{$reads.now.settings.anatomiaFolder}` |
| `fallbackReviewer` | `codex-sol` `claude-opus` | 必須 | `{$reads.now.settings.fallbackReviewer}` |
| `workerCount` | 整数 | 必須 | `{$reads.now.settings.workerCount}` |
| `concordiaContextEnabled` | 真偽 | 任意 | `{$reads.now.settings.concordiaContextEnabled}` |
| `securityScanEnabled` | 真偽 | 任意 | `{$reads.now.settings.securityScanEnabled}` |
| `securityFailOnSeverity` | `critical` `high` `medium` `low` | 任意 | `{$reads.now.settings.securityFailOnSeverity}` |
| `securityMaxCostUsd` | 数 | 任意 | `{$reads.now.settings.securityMaxCostUsd}` |

答えの中身は使わない。行えたかどうかだけを見る。

送らない項目は今のまま。ただし `concordiaContextEnabled` `securityScanEnabled` `securityFailOnSeverity` `securityMaxCostUsd` は、送らないと初めの値に戻る。だから宣言は、画面に出さない時もこの 4 つの今の値を一緒に送る。`anatomiaFolder` `fallbackReviewer` `workerCount` は必ず要る。鍵の項目も同じ口が受けるが、ここには書かない。 断りは `error` に英語の文で返り、分けられる語が無い。

### `settings.remove-github`

GitHub につなぐ鍵を消す。段は `human`。行う前に確かめる。使うパーツ: `set-keys`

今の口: `PUT /api/settings`

| 渡す物 | 型 | 必須 | 中身 |
|---|---|---|---|
| `anatomiaFolder` | 文字 | 必須 | `{$reads.now.settings.anatomiaFolder}` |
| `fallbackReviewer` | `codex-sol` `claude-opus` | 必須 | `{$reads.now.settings.fallbackReviewer}` |
| `workerCount` | 整数 | 必須 | `{$reads.now.settings.workerCount}` |
| `concordiaContextEnabled` | 真偽 | 任意 | `{$reads.now.settings.concordiaContextEnabled}` |
| `securityScanEnabled` | 真偽 | 任意 | `{$reads.now.settings.securityScanEnabled}` |
| `securityFailOnSeverity` | `critical` `high` `medium` `low` | 任意 | `{$reads.now.settings.securityFailOnSeverity}` |
| `securityMaxCostUsd` | 数 | 任意 | `{$reads.now.settings.securityMaxCostUsd}` |
| `removeGitHubApp` | 真偽 | 必須 | `true` |

答えの中身は使わない。行えたかどうかだけを見る。

設定を保存するのと同じ口。 断りは `error` に英語の文で返り、分けられる語が無い。

## 移る先

`#settings-capacity`、`#settings-hosts`、`#settings-review`、`#settings-security`、`/settings`
