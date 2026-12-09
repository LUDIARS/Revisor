// 状態 DB の契約を SQLite の実装で回す (Postgres は test/db/revisor-db-contract-postgres.test.mjs)。
import { defineRevisorDbContract } from "./shared/revisor-db-contract.mjs";

defineRevisorDbContract("sqlite");
