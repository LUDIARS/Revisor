// 塊の置き場と保存期間の契約を SQLite の実装で回す (Postgres は test/db/revisor-retention-contract-postgres.test.mjs)。
import { defineRevisorRetentionContract } from "./shared/revisor-retention-contract.mjs";

defineRevisorRetentionContract("sqlite");
