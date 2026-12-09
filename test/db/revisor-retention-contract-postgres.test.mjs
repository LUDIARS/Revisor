// 塊の置き場と保存期間の契約を Postgres の実装で回す (SQLite は test/revisor-retention-contract-sqlite.test.mjs)。
// テスト用のクラスタの TEST_DATABASE_URL が要る。 無ければ skip せずに失敗する。
import { defineRevisorRetentionContract } from "../shared/revisor-retention-contract.mjs";

defineRevisorRetentionContract("postgres");
