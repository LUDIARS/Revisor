import { getMeta, setMeta } from "./revisor-db.mjs";

export const PR_LIST_REVISION_SCHEMA_KEY = "pr_list_revision_schema";
const SCHEMA_KEY = PR_LIST_REVISION_SCHEMA_KEY;
// 版 2 で塊の表 (pull_request_blobs) の trigger を足した。 古い版の DB は開いたときに足す。
export const PR_LIST_REVISION_SCHEMA_VERSION = "2";
const SCHEMA_VERSION = PR_LIST_REVISION_SCHEMA_VERSION;
export const PR_LIST_REVISION_KEY = "pr_list_revision";
const REVISION_KEY = PR_LIST_REVISION_KEY;
const TABLES = [
  "pull_requests",
  "pull_request_anatomia",
  "pull_request_review_reports",
  "pull_request_blobs",
  "repositories",
];

/** @implements SPEC-PR-LIST-REVISION */
export async function ensurePrListRevision(db) {
  if (await getMeta(db, SCHEMA_KEY) === SCHEMA_VERSION) return;
  await db.transaction(async (tx) => {
    // Another process may have installed the triggers while we waited for the lock.
    if (await getMeta(tx, SCHEMA_KEY) === SCHEMA_VERSION) return;
    if (await getMeta(tx, REVISION_KEY) === null) await setMeta(tx, REVISION_KEY, "0");
    for (const table of TABLES) {
      for (const operation of ["INSERT", "UPDATE", "DELETE"]) {
        // Both identifiers come from fixed internal lists, never API input.
        await tx.exec(`
          CREATE TRIGGER IF NOT EXISTS pr_list_revision_${table}_${operation.toLowerCase()}
          AFTER ${operation} ON ${table}
          BEGIN
            UPDATE meta SET value = CAST(value AS INTEGER) + 1 WHERE key = '${REVISION_KEY}';
          END`);
      }
    }
    await setMeta(tx, SCHEMA_KEY, SCHEMA_VERSION);
  });
}

/** Return null rather than cache indefinitely if the required revision is missing. */
export async function readPrListRevision(db) {
  const revision = await getMeta(db, REVISION_KEY);
  return revision === null ? null : `pr-list-v1:${revision}`;
}
