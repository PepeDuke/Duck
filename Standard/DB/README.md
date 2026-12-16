# DB: MySQL syntax on SQLite and Postgres

Duck's `DB` namespace takes SQL written the way MySQL reads it and translates
it for the database the connection uses. The same query text runs on SQLite
and on Postgres, and a construct that cannot run the same way on both is
refused with its line and column instead of being left for one database to
reject, or worse, to run differently. The Duck API is described in the
[Duck README](../../README.md#databases); this page is the dialect.

| File | What it is |
| --- | --- |
| `DB.dk` | The Duck API: `DB.Open`, `DbConnection`, `DbStatement`, `DbRows`, `DbError`. |
| `DB.cpp`, `DB.h` | The native runtime: connections, parameters, cursors, transactions, both drivers. |
| `Sql.cpp`, `Sql.h` | The translator. |
| `vendor/sqlite` | SQLite 3.55.0, the amalgamation, public domain. Not in git: CMake downloads it ([Vendor.cmake](../../Vendor.cmake)). |

duckc checks `SQL"..."` literals with the same translator while it compiles,
for every database, without a connection: everything on this page except the
upsert key rule (which needs the schema) is a compile error there.

Tests: `Tests/db_sql.cases` runs through `Tests/DbCheck.cpp` on SQLite and,
with `DUCK_TEST_POSTGRES` set, on Postgres; `Tests/db.py` also checks the Duck
API and how programs link.

## Rules every database keeps

- **Names are case-insensitive.** Tables, columns and indexes are lowercased
  and quoted, so `Players`, `PLAYERS` and `` `players` `` are one table, and a
  name that is reserved on one database only (`user`, `offset`) still works.
- **Text compares case-sensitively**, as with MySQL's `utf8mb4_bin`: `'a' = 'A'`
  is false, and so is `'abc' LIKE 'A%'`. Use `LOWER()` on both sides to ignore
  case. `COLLATE` is refused.
- **`/` divides exactly**: `7 / 2` is 3.5 everywhere. `DIV` divides whole
  numbers (`7 DIV 2` is 3, `-7 DIV 2` is -3), and `MOD` and `%` give the remainder.
- **A condition is a comparison.** MySQL and SQLite treat numbers as
  conditions (`WHERE flag`, `0 || 1`); Postgres does not. Write `flag <> 0`,
  or use a `BOOLEAN` column, which works bare on all of them.
- **`BOOLEAN` takes `TRUE` and `FALSE`.** On Postgres it is a real boolean, so
  write `active = TRUE` (or `active`), not `active = 1`. Rows read booleans as
  1 and 0 everywhere.
- **`DATETIME` and `TIMESTAMP` are UTC with millisecond precision.** `NOW()`
  and its synonyms give UTC. They are stored as `YYYY-MM-DD HH:MM:SS.fff` text
  on SQLite and as `TIMESTAMP(3)` on Postgres.
- **Integers are 64-bit and signed.** `BIGINT UNSIGNED` is a signed `BIGINT`.
- **`DECIMAL` is binary floating point on SQLite** (`REAL`) and exact on
  Postgres (`NUMERIC`). Keep money in whole cents.
- **SQLite tables are `STRICT`**, so a column only holds values of its type,
  as on MySQL in strict mode.
- **Foreign keys are enforced** on SQLite too.
- **Values go in `?` parameters**, never in the SQL text.

## Statements

| MySQL | What happens |
| --- | --- |
| `SELECT`, `WITH`, `UNION`, joins, subqueries, window functions | Translated expression by expression. `LIMIT a, b` becomes `LIMIT b OFFSET a`. |
| `SELECT ... FOR UPDATE`, `FOR SHARE`, `LOCK IN SHARE MODE` | Postgres locks the rows; SQLite drops the clause, since its transactions lock the whole database (`BEGIN IMMEDIATE`). |
| `INSERT`, multi-row `VALUES`, `INSERT ... SELECT` | Translated. |
| `INSERT IGNORE` | `ON CONFLICT DO NOTHING`: rows that would duplicate a unique key are skipped. Unlike MySQL, other failures (a missing `NOT NULL` value, a failed `CHECK`) still fail. |
| `INSERT ... ON DUPLICATE KEY UPDATE` | `ON CONFLICT (key) DO UPDATE`. `VALUES(col)` and the row alias form (`VALUES (...) AS new ... new.col`) both read the new row; a bare column is the existing row's. The inserted columns must be named and must cover exactly one unique key (see below). |
| `REPLACE INTO` | Updates the inserted columns of the row with the same key, or inserts it. Unlike MySQL, the old row is not deleted first, so columns the statement does not insert keep their values. The same key rule applies. |
| `UPDATE`, `DELETE` | One table. `LIMIT` and `ORDER BY` are refused: Postgres has neither. Select the rows' keys in a `WHERE ... IN (SELECT ...)` instead. |
| `CREATE TABLE [IF NOT EXISTS]` | `AUTO_INCREMENT` becomes `INTEGER PRIMARY KEY AUTOINCREMENT` (SQLite) or an identity column (Postgres); inline `KEY`/`INDEX` become separate `CREATE INDEX` statements named `table_index`; `UNIQUE KEY` becomes a named constraint; `ENUM('a', 'b')` becomes text with a `CHECK`; `FOREIGN KEY ... ON DELETE/UPDATE` is kept; `ENGINE`, `CHARSET` and other table options are dropped. `CREATE TABLE ... LIKE/AS` is refused. |
| `CREATE [UNIQUE] INDEX`, `DROP INDEX name ON table` | Index names are prefixed with the table's, since both databases keep index names per schema. |
| `ALTER TABLE` | `ADD [COLUMN]`, `DROP [COLUMN]`, `RENAME [COLUMN | TO]`, `ADD INDEX/KEY/UNIQUE`, `DROP INDEX`, several separated by commas. `MODIFY` and `CHANGE` are refused: SQLite cannot change a column. Add a new column and copy the data. |
| `DROP TABLE [IF EXISTS] a, b` | One statement per table, in the order given: drop the tables that refer to another first. |
| `CREATE VIEW`, `DROP VIEW` | Translated. |
| `TRUNCATE [TABLE] t` | `DELETE FROM` on SQLite. |
| `START TRANSACTION`, `BEGIN`, `COMMIT`, `ROLLBACK`, `SAVEPOINT` | Passed on, but prefer `db.Transaction`, which also retries. |

Anything else (`LOAD DATA`, `SHOW`, `SET`, stored procedures, temporary
tables) is refused.

### Which key an upsert checks

MySQL updates the row whichever unique key the new row collides with.
`ON CONFLICT` names one key, so the translator asks the database for the
table's unique keys (the primary key and each `UNIQUE` index) and picks the
one the inserted columns cover. When they cover none (no row can conflict) or
several (only one could be checked), the statement is refused on both
databases: insert just the columns of the key you mean, plus the values. A
table created in the same script as the upsert is not known yet, so run them
separately.

## Expressions

| MySQL | SQLite | Postgres |
| --- | --- | --- |
| `&&`, `\|\|`, `!`, `!=` | `AND`, `OR`, `NOT`, `<>` | the same |
| `a <=> b` | `a IS b` | `a IS NOT DISTINCT FROM b` |
| `a DIV b`, `a MOD b` | `/`, `%` | `/`, `%` |
| `'it''s'`, `'a\tb'`, `"text"`, `X'0aff'`, `0x0aff` | strings and bytes, escapes decoded | the same |
| `LIKE` | case-sensitive, `\` escapes `%` and `_` | the same |
| `CONCAT(a, b, ...)` | NULL when any part is | the same |
| `CAST(x AS SIGNED / UNSIGNED / CHAR / DECIMAL / DOUBLE / DATE / DATETIME / TIME / BINARY)`, `CONVERT(x, type)` | numbers round to whole ones, as on MySQL | the same |
| `GROUP_CONCAT([DISTINCT] x [ORDER BY ...] [SEPARATOR s])` | `group_concat` | `string_agg` |
| `&`, `\|`, `~`, `<<`, `>>` | bitwise, as on MySQL | the same |

Functions: `COUNT SUM AVG MIN MAX COALESCE IFNULL NULLIF IF GREATEST LEAST
CONCAT CONCAT_WS LOWER LCASE UPPER UCASE TRIM LTRIM RTRIM LENGTH OCTET_LENGTH
CHAR_LENGTH CHARACTER_LENGTH SUBSTRING SUBSTR MID REPLACE LEFT RIGHT LOCATE
INSTR REPEAT ABS SIGN ROUND CEIL CEILING FLOOR SQRT EXP LN LOG10 PI POW POWER
MOD RAND LAST_INSERT_ID`, the window functions `ROW_NUMBER RANK DENSE_RANK LAG
LEAD FIRST_VALUE LAST_VALUE`, and for dates and times `NOW CURRENT_TIMESTAMP
UTC_TIMESTAMP LOCALTIMESTAMP SYSDATE CURDATE CURRENT_DATE UTC_DATE DATE YEAR
MONTH DAY DAYOFMONTH HOUR MINUTE SECOND UNIX_TIMESTAMP FROM_UNIXTIME DATEDIFF
EXTRACT(unit FROM d) DATE_ADD DATE_SUB ADDDATE SUBDATE TIMESTAMPDIFF`. A
function not on the list is refused.

`LENGTH` counts bytes and `CHAR_LENGTH` characters, as on MySQL.
`DATE_ADD(d, INTERVAL n unit)` takes `SECOND MINUTE HOUR DAY WEEK MONTH YEAR`;
`d + INTERVAL n unit` is refused, so write `DATE_ADD`. `TIMESTAMPDIFF` takes
`SECOND` to `WEEK`, since months differ in length. `LAST_INSERT_ID()` is the
id the connection's last insert generated; on Postgres it fails until the
connection has inserted into a table with an `AUTO_INCREMENT` column.

## Refused

| Construct | Why, and what to write |
| --- | --- |
| `XOR` | Write `(a OR b) AND NOT (a AND b)`. |
| `a ^ b` | Bitwise XOR: SQLite has none. Write `(a \| b) & ~(a & b)`. |
| `REGEXP`, `RLIKE` | SQLite has no regular expressions: use `LIKE`. |
| `GROUP_CONCAT(DISTINCT x SEPARATOR s)` | SQLite takes only the `,` separator with `DISTINCT`. |
| `INSERT ... SET` | Write `INSERT INTO t (columns) VALUES (...)`. |
| `BINARY x` | Text already compares exactly. |
| `COLLATE` | Text compares exactly; use `LOWER()` for case-insensitive comparison. |
| `x + INTERVAL n unit` | Use `DATE_ADD` or `DATE_SUB`. |
| `MATCH ... AGAINST`, `SOUNDS LIKE` | No common form. |
| `STRAIGHT_JOIN`, `SQL_CALC_FOUND_ROWS`, `HIGH_PRIORITY`, `LOW_PRIORITY`, `DELAYED` | MySQL-only hints: write `JOIN`, run a `COUNT(*)`, or leave them out. |
| `/*! ... */` | MySQL version comments. |
| `b'0101'`, `\0` in a string | Bit literals and NUL characters. |
| `UPDATE ... LIMIT`, `DELETE ... ORDER BY` | Postgres has neither. |
| `ALTER TABLE ... MODIFY/CHANGE` | SQLite cannot change a column. |

## Errors

Every failure gives a `DbError` that means the same on both databases:

| DbError | SQLite | Postgres SQLSTATE |
| --- | --- | --- |
| `Retry` | `SQLITE_BUSY`, `SQLITE_LOCKED` | 40001 serialization failure, 40P01 deadlock, 55P03 lock not available |
| `Duplicate` | unique, primary key | 23505 |
| `ForeignKey` | foreign key | 23503 |
| `NotNull` | not null | 23502 |
| `Check` | check (also a wrong `ENUM` value) | 23514 |
| `Connection` | cannot open, I/O, read-only, not a database | class 08, 53, 57P |
| `Syntax` | a translation error (with line and column), or a missing table or column | class 42 |
| `Other` | anything else | anything else |

`ErrorCode()` gives the database's own code: SQLite's extended result code as
a number, or the Postgres SQLSTATE.

## Drivers

**SQLite** is built into the runtime with math functions, without extension
loading, and with double-quoted strings turned off (`"x"` is always a name to
SQLite, which is why the translator rewrites MySQL's `"text"` to `'text'`).
Each connection turns on foreign keys and case-sensitive `LIKE` and waits up
to 5 seconds for a busy database; a file database uses WAL, so readers do not
block the writer. Transactions start with `BEGIN IMMEDIATE`, so a second writer
waits at the start instead of failing halfway.

**Postgres** goes through libpq, loaded the first time a program connects:
`libpq.dll` on Windows (from a Postgres installation, beside the program or on
`PATH`), `libpq.so.5` on Linux (`apt install libpq5`). `DUCK_LIBPQ` names
another file. The connection string is any libpq URI, such as
`postgres://user:password@host:5432/game?sslmode=require`, or
`postgres:///game` for the local socket. Each connection uses UTF-8 and the
UTC time zone.

Each connection caches the translations of the SQL it runs (and SQLite its
prepared statements), so a query used again skips the parse and, for an
upsert, the key lookup. A statement that changes the schema clears the cache.
