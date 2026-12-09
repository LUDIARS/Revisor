import { createHash } from "node:crypto";

// Postgres のスキーマの指紋 (設計 §5.6)。 pg_catalog から、Revisor のスキーマ (接続の
// current_schema) の表・列・制約・索引・trigger・関数・sequence の定義を読み、並べて SHA-256 にする。
//
// migration を当てた後の指紋が `EXPECTED_SCHEMA_FINGERPRINT` と違えば、開くのを断る
// (台帳の外で手で変えたスキーマの上では動かない)。 migration を足したら、テスト
// (test/db/postgres-schema.test.mjs) が出す新しい値に書き換える。
//
// 持ち主・権限・統計は含めない (配備先のロールに依らず同じ値になるように)。

/** 台帳の最新の版を当てたスキーマの指紋。 */
export const EXPECTED_SCHEMA_FINGERPRINT = "8fd40528b47197acd5c398d7d749306116eb1439e9bb14ccc3b37b49253a179a";

const FINGERPRINT_SQL = `
WITH target AS (SELECT oid FROM pg_namespace WHERE nspname = current_schema())
SELECT kind, name, detail FROM (
  SELECT 'table' AS kind, c.relname::text AS name, c.relkind::text AS detail
    FROM pg_class c WHERE c.relnamespace = (SELECT oid FROM target) AND c.relkind IN ('r', 'p')
  UNION ALL
  SELECT 'column', c.relname || '.' || a.attname,
      format_type(a.atttypid, a.atttypmod)
      || ' not_null=' || a.attnotnull::text
      || ' default=' || coalesce(pg_get_expr(d.adbin, d.adrelid), '')
      || ' collation=' || coalesce(co.collname, '')
      || ' identity=' || a.attidentity::text
      || ' generated=' || a.attgenerated::text
    FROM pg_attribute a
    JOIN pg_class c ON c.oid = a.attrelid
    LEFT JOIN pg_attrdef d ON d.adrelid = a.attrelid AND d.adnum = a.attnum
    LEFT JOIN pg_collation co ON co.oid = a.attcollation
    WHERE c.relnamespace = (SELECT oid FROM target) AND c.relkind IN ('r', 'p')
      AND a.attnum > 0 AND NOT a.attisdropped
  UNION ALL
  SELECT 'constraint', c.relname || '.' || con.conname, pg_get_constraintdef(con.oid)
    FROM pg_constraint con JOIN pg_class c ON c.oid = con.conrelid
    WHERE con.connamespace = (SELECT oid FROM target)
  UNION ALL
  SELECT 'index', i.relname::text, pg_get_indexdef(i.oid)
    FROM pg_index x JOIN pg_class i ON i.oid = x.indexrelid
    WHERE i.relnamespace = (SELECT oid FROM target)
  UNION ALL
  SELECT 'trigger', c.relname || '.' || t.tgname, pg_get_triggerdef(t.oid)
    FROM pg_trigger t JOIN pg_class c ON c.oid = t.tgrelid
    WHERE c.relnamespace = (SELECT oid FROM target) AND NOT t.tgisinternal
  UNION ALL
  SELECT 'function', p.proname::text, pg_get_functiondef(p.oid)
    FROM pg_proc p WHERE p.pronamespace = (SELECT oid FROM target)
  UNION ALL
  SELECT 'sequence', c.relname::text,
      format_type(s.seqtypid, NULL) || ' start=' || s.seqstart || ' increment=' || s.seqincrement
      || ' min=' || s.seqmin || ' max=' || s.seqmax || ' cycle=' || s.seqcycle::text
    FROM pg_sequence s JOIN pg_class c ON c.oid = s.seqrelid
    WHERE c.relnamespace = (SELECT oid FROM target)
) AS shape
ORDER BY kind COLLATE "C", name COLLATE "C", detail COLLATE "C"`;

/** 指紋の元になる行 (並べた順)。 `query(sql)` は行の配列を返す関数。 */
export async function readSchemaShape(query) {
  const rows = await query(FINGERPRINT_SQL);
  return rows.map((row) => `${row.kind}\t${row.name}\t${String(row.detail).replace(/\r\n?/g, "\n")}`);
}

/** スキーマの指紋 (SHA-256 の 16 進)。 */
export async function schemaFingerprint(query) {
  return createHash("sha256").update((await readSchemaShape(query)).join("\n"), "utf8").digest("hex");
}
