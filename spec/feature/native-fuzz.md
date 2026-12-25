# C++ 版の fuzz

## 目的

Revisor は、PR の差分・HTTP の要求・モデルの返事・git の設定など、自分では書いていないものを読む。
C++ 版 (`native/`) では、読み取りの誤りがメモリの破壊やプロセスの停止になりうる。壊れた入力でも
落ちないことを、入力の見本の全件実行と libFuzzer の 2 つで確かめる。

## SPEC-NATIVE-FUZZ: 入口と見本

- 入口は `native/fuzz/<層>/fuzz_<対象>.cpp`、見本は `native/fuzz/<層>/corpus/<対象>/` に置く。

  | 対象 | 読むもの |
  |---|---|
  | `js_json`・`js_text` | JSON と、壊れたものを含む UTF-8 |
  | `diff_text` | PR の差分と本文 (漏えいの検査・分類・公開できない語の検査) |
  | `host_policy` | Host ヘッダと許可するホストの設定 |
  | `api_contracts` | API の本文 (提出・再審査・登録・検証の記録・リリース) |
  | `request_handler` | HTTP の要求 1 件 (道の振り分け・UI・WebSocket の受付) |
  | `websocket_reader` | 画面が WebSocket で送るバイト列 (フレームの分割・マスク・長さ) |
  | `blob_codec` | 状態 DB の圧縮した本文 |
  | `remote_url` | リモートの URL と push の引数 |
  | `cloud_build_result` | 外部の実行役が受け渡し場所に置く `result.json` |
  | `model_reply`・`quiz_reply` | モデルの返事と、画面から来る答え |

- `ctest` は `fuzz_corpus_<対象>` (ラベル `sanitize`) で見本を全件流す。コンパイラを選ばない。
- Node 版と同じ文言で入力を断る例外 (`js::ThrownError` など、入口に名前を書いたもの) は合格とする。
  それ以外の例外が入口の外へ出たら、クラッシュと同じく失敗とする。移植した関数は Node 版と同じ
  例外で断る契約なので、規約 (RULE_CODE_CPP §C3.8) の「例外も失敗」はこの範囲で読む。
- 入口は落ちないことに加えて、往復で値が変わらないことなど、どの入力でも守る性質を確かめる。
- 落ちた入力は、直した変更と一緒に見本へ足す。

## libFuzzer で回す

clang で `fuzz` の preset (`native/CMakePresets.json`) を使うと、依存も含めて ASan・UBSan 付きでビルドする。

```
cmake -S native -B build-fuzz --preset fuzz
cmake --build build-fuzz
build-fuzz/fuzz/revisor_native_fuzz_diff_text -max_total_time=60 new-inputs native/fuzz/logic/corpus/diff_text
```
