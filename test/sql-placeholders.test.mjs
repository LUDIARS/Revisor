import assert from "node:assert/strict";
import test from "node:test";
import { toPostgresPlaceholders } from "../src/postgres/sql-placeholders.mjs";

test("numbers the positional parameters in order", () => {
  assert.equal(
    toPostgresPlaceholders("SELECT * FROM jobs WHERE status IN (?, ?) AND id = ? LIMIT ?"),
    "SELECT * FROM jobs WHERE status IN ($1, $2) AND id = $3 LIMIT $4",
  );
});

test("leaves question marks in literals, quoted identifiers and comments alone", () => {
  assert.equal(
    toPostgresPlaceholders("SELECT 'a ? b', 'it''s ?', \"col?\" FROM t -- why?\nWHERE x = ? /* or ? */ AND y = ?"),
    "SELECT 'a ? b', 'it''s ?', \"col?\" FROM t -- why?\nWHERE x = $1 /* or ? */ AND y = $2",
  );
});

test("leaves dollar-quoted bodies alone", () => {
  assert.equal(
    toPostgresPlaceholders("SELECT $$ ? $$, $tag$ ? $tag$, ?"),
    "SELECT $$ ? $$, $tag$ ? $tag$, $1",
  );
});

test("returns the same text for a statement without parameters", () => {
  const sql = "SELECT count(*) AS count FROM jobs";
  assert.equal(toPostgresPlaceholders(sql), sql);
  assert.equal(toPostgresPlaceholders(sql), sql, "cached");
});
