# Revisor の並列審査と長時間テスト（隔離候補）

## 12/29 結合の境界

基準は Revisor feat/cpp-rewrite の fdd9af449a3b689422a514e1d855e20d39db4f87。
12/27 の確認時点で #6 は Draft。投機専用枝 c33b46e9278529a400c109de75a86590bfff7a39 は別系統のまま。
この候補は CLI の明示的な合成試験に限る。従来の審査、登録テスト、main、マージ、通知先、認可、実行モデル、Node 版と CI 設定は変えない。

| 固定した実装 | 再利用と残件 |
|---|---|
| Claude 12/14 00e8467、12/23 905e431、12/25 33791db | review_scheduler の PR・段階プールと plan-run のノード並列が既存。前者は維持。後者の InProcessLeaseTable を使い、各検査の中では既存の plan-run を呼ぶ合成試験にした。 |
| Claude 12/25 c7e7a53、ab713b3 | registered_checks.cpp の setup、Augur のドメイン並列、TestUnits の進捗を保持。従来の未宣言テストは直列のまま。現行カタログから安全な独立性を自動推定しない。 |
| Claude 12/25 f53f0a1、3a43454 | Concordia 通知の outbox は再送可能。既存 POST /v1/revisor/notices の text、ts、event、repository、prNumber と同じ本文・ts の重複排除を維持。合成キューからこの API へ送信しない。 |
| Claude 12/26 8ac41e3、166bc82 → #38、#40 | ReadChain の再開と Celeritas を維持。進捗を読み直せても実行中プロセスの終了確認にはならない。新キューは検査単位の実行権と停止確認を記録する。 |
| spec/plan/native-migration.md 段6、spec/feature/cloud-build-exchange.md、.github/workflows/native.yml | cloud-build は依頼・結果の受渡し。GitHub CI はビルドと検証。任意ジョブの配布や認証済み実行先は今回未確認。稼働中の他担当や未提出の作業については判断しない。 |

## 基盤用 UI 例

配置は native/tests/worker/foundation/revisor-test-review/。Cc #25 c3c803a6fbceb6fd2dfdf0662e03ba587c3f9120 の ANA 契約 1.0.0 にある parse_catalog、parse_flow、check_flow、check_values を使用。Cc feat/cpp-p7i-p8 の 458afb37 と contract は同内容。#11 は統合済み、#24 e84a2aaf と #25 は照合時点で未統合。Cc 側のソースは変更していない。

- flow.json、catalog.json、input.json をセットで表示する。foundation は配置分類。Name に / を使えないため flow は revisor-test-review。未定義の group キーを加えない。personal には登録しない。
- 起動は person のみ。once=entity のため、呼出側は世代と入力を固定した ID を entity に渡す。合成 PR、head、base、版のハッシュ、世代、suite、ttl-ms をすべて固定する。今回の実測は full。short は型宣言のみ。承認の対象はこの合成検査の開始だけ。
- 承認待ち → 明示承認 → Pending と run ID を表示 → 独立検査と長時間検査を追跡 → recorded → 版、run、受領記録、模擬通知を再確認 → confirmed。拒否、期限切れ、取消、失敗の行先を別にした。Cc 側は同時に一つの依頼、並列処理は Revisor の内側。Cc の run と Revisor の run は別の ID で対応表が必要。
- completed が意味するのは合成試験の記録確認だけ。予測、キューの reported、通知、プロセスの終了だけで審査通過にしない。最新の head/base、差分、ルールと全必須検査、流出検査、承認、ブランチ保護を正規経路で再検証するまで統合・公開しない。
- synthetic.review.run と synthetic.review.verify は試験用カタログ内のみ。現行 Cc の ana/evidence/revisor_provider.hpp は review.evidence.read、publication.state.read、publication.main.verify の読取だけ。#25 の connect/skill_chain.cpp はイベント専用で by_person を受けない。人物起動は既存 ANA FlowDefinition の経路を使う。実 UI、MCP 登録、Engine の起動、実プロバイダー、実通知の結合は未実施。

## コントローラーの扱い

SQLite 有効ビルドの revisor-native review-queue <private-dir>。所有者専用の空ディレクトリに限定して使う。標準入力の JSON 1 行を一度だけ処理する。信頼された単一管理ホスト内の試験用で、ネットワークからの入力口は作らない。署名検証も外部からの停止確認も代行しない。

- init で slots、cpu、ramMiB、cpuMs を固定する。submit の plan は smoke.py の make_plan を参照。必須検査を依存順に並べ、版、入力・環境 digest、隔離、排他資源、上限を指定。未宣言なら変換側で unknown を明記し単独実行。欠落、循環、上限超過は拒否。全計画の canonical SHA-256 が run ID。異なる内容には世代更新が必要。
- claim が検査と試行ごとの ticket を発行。直近の割当が古い審査を優先し、同順位なら short / long を交互に選ぶ。先頭が枠・CPU・RAM の空き、または単独実行を待つ間は追い越さない (大きな要求が飢えないため)。先頭が排他資源だけを待つ間は、その資源の順番を保ったまま、資源を使わない後続の検査に空き枠を渡す (長時間検査が 1 つの資源を持つ間に全審査を止めないため)。予算は起動ごとに最大 CPU 時間を前払いし返金しない。実 OS の制限は別途必要。
- ack 後に実行。beat は増加する seq と checkpoint のハッシュだけを保存する。30 秒を超えた失効、期限、世代交代、cancel は再配布を保留する。子孫を含めて停止を確認した管理側の stopped まで枠と排他を保持。transient は停止済みの一時障害だけ。再試行は最大 1 回。実行を途中位置から再生するには提供者による実体の保管と検証が別途必要。
- finish は run、id、ticket、head、base、evidence、exit を照合する。旧結果、二重確定、非ゼロ終了は成功にならない。証跡の真正性はこのキューでは検証しない。status で確定済みの事実と最新64イベントを再読。時刻は取引開始後に採取し逆行を拒否。期限の評価は操作時。常駐監視は無く、接続側に定期照会が必要。
- 既存 store::Db の BEGIN IMMEDIATE で一つの専用 DB に保存。上限は検査40件/計画、履歴を含む32計画、16枠。満杯で拒否する。異なるホストの共有ファイル運用、無期限保持、電源断保証は対象外。既存プールとは予算を共有しないため実配布前に重複予約を排除する。

## 再現

Linux、GCC 14.2、C++23。固定サブモジュールを準備し、以下の対象だけを実行する。過去の 42/46 の環境拒否4件を含む全体試験は再実行しない。

```sh
cmake -S native -B build --preset ninja-dev -DCMAKE_CXX_FLAGS_RELEASE="-O0 -DNDEBUG"
cmake --build build -j4 --target revisor-native revisor_native_test_{review_queue,plan_scheduler,plan_executor,review_scheduler,test_units,concordia_notices,review_chain,review_chains}
ctest --test-dir build -R '^revisor[.]native[.](review_queue|plan_scheduler|plan_executor|review_scheduler|test_units|concordia_notices|review_chain|review_chains)$' --output-on-failure
F=native/tests/worker/foundation/revisor-test-review
python3 "$F/smoke.py" build/revisor-native --start-synthetic >measured.jsonl
# CC は上記 #25 固定版の読取用ルート。契約のソースだけを Revisor のビルド済み Lapilli と照合する。
g++ -std=c++23 -I"$CC/native/src" -Ilib/lapilli/native/include -Ibuild/_deps/lorica-src/include -Ibuild/_deps/json-src/include "$F/validate.cpp" "$CC"/native/src/ana/contract/{flow,cbor,catalog,state,primitives}.cpp "$CC/native/src/shared/iso_time.cpp" build/_deps/lapilli-build/liblapilli_{crypto,core}.a -lcrypto -o validate-flow
(cd "$F" && "$OLDPWD/validate-flow")
```

smoke.py は一時 Git の2コミットに input.json のサンプル SHA を置き換え、コピーした作業領域で固定 sleep を実際に実行する。plan-run の終了コードだけに頼らず各 NodeOutcome の世代、計画、検査、ツリー、終了状態、標準エラーを確認。lint、build、unit、soak は独立、integration は build と unit に依存。名称は負荷の模擬。時刻を進める C++ 単体試験と、実時間を使うスモークを区別する。

## 結合の条件

12/28 までに Cc 担当が基盤分類の正式な配置、人物起動・承認・再照会、通知の互換性を確定。Augur/実行担当は承認済みプールと固定入力、検査版、独立性、証跡、停止確認、チェックポイントの復元責任を明示する。12/29 は合成限定で担当間の run 対応、更新時失効、通信断からの照合、承認不足と通知再送を一回の結合試験で確認する。権限がない場合は未接続として保留。実環境での次段階は承認済みの隔離ランナーで最大4枠、4 CPU、8 GiB、2時間を上限案とし、10秒ごとの心拍、30秒超の切断、子孫回収、メモリ、実費と待ち時間を計測。今回この実機試験は起動していない。
