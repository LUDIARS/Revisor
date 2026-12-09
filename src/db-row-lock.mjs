// 行の lock (spec/feature/kvs-signals.md の SPEC-KVS-SIGNALS-ROW-LOCKS)。
//
// 審査キュー (jobs) の書き込みは、Postgres では全体の書き込み lock を取らない "rows" の
// トランザクション (`db-port.mjs`) で行い、触る行だけを lock する:
//   - 取り出しと掃除は `FOR UPDATE SKIP LOCKED`: 他が持っている行は待たずに飛ばす
//     (2 本のワーカーが同じ job を取らない。 掃除と取り出しが互いを待たない)。
//   - 1 件の更新 (終局・昇格・中断) は `FOR UPDATE`: 持ち主の commit を待ち、最新の行を読む。
//   - 同じ (repo, number, head) の投入は、その key の transaction の advisory lock で 1 本ずつにする
//     (まだ行が無いので、行の lock では重複を防げない)。
// SQLite は "rows" も BEGIN IMMEDIATE (ファイル全体の書き込みロック) なので、ここは何もしない。

/** SELECT の末尾に付ける lock の句。 `skipLocked` は他が持つ行を飛ばす。 */
export function forUpdate(tx, { skipLocked = false } = {}) {
  if (tx.kind !== "postgres") return "";
  return skipLocked ? " FOR UPDATE SKIP LOCKED" : " FOR UPDATE";
}

/**
 * 名前 (と値) ごとの transaction の advisory lock を取る。 全体の書き込み lock
 * (`revisor.state-write`、1 つの bigint の鍵) とは鍵の空間が違う (2 つの int の鍵)。
 */
export async function lockKey(tx, namespace, value) {
  if (tx.kind !== "postgres") return;
  await tx.query("SELECT pg_advisory_xact_lock(hashtext(?), hashtext(?))", [namespace, String(value)]);
}
