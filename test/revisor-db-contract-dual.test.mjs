// 状態 DB の契約を二重書きの口で回す (正本も影も SQLite のファイル。 spec/feature/state-db-dual-write.md)。
// 呼ぶ側から見て、二重書きの口は正本だけの口と同じに動く。
import { defineRevisorDbContract } from "./shared/revisor-db-contract.mjs";

defineRevisorDbContract("dual-sqlite");
