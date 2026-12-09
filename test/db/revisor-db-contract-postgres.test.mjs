// 状態 DB の契約を Postgres の実装で回す (SQLite は test/revisor-db-contract-sqlite.test.mjs)。
// テスト用のクラスタの TEST_DATABASE_URL が要る。 無ければ skip せずに失敗する。
import { defineRevisorDbContract } from "../shared/revisor-db-contract.mjs";

defineRevisorDbContract("postgres");
