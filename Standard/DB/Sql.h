// DB SQL: MySQL syntax, translated for each database driver.
//
// Programs write their queries the way MySQL reads them: `?` parameters,
// backtick names, AUTO_INCREMENT, ON DUPLICATE KEY UPDATE, LIMIT a, b,
// IFNULL, NOW(), LAST_INSERT_ID() and so on. duck_sql_translate checks a
// script and rewrites it for one database, so the same text runs on every
// driver. What it cannot express on a database is reported with the line and
// column of the construct, rather than left for the database to reject.
//
// The rules all drivers share (see Standard/DB/README.md for the full list):
//   - Names are case-insensitive: they are lowercased and quoted.
//   - Text compares case-sensitively, as with a binary collation.
//   - `/` divides exactly; DIV divides whole numbers.
//   - DATETIME and TIMESTAMP hold UTC with millisecond precision.
//   - BOOLEAN takes TRUE and FALSE.
//
// Plain C ABI with no C++ runtime, like the other standard runtimes.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { DUCK_SQL_SQLITE = 1, DUCK_SQL_POSTGRES = 2 };

// An upsert (ON DUPLICATE KEY UPDATE, REPLACE) needs the unique key it
// conflicts on. The driver writes the unique keys of `table` (lowercase) as
// column lists, "a,b;c", and returns 1, or returns 0 when the table does not
// exist. With no callback (duckc checking SQL"..." literals) the schema is
// unknown and everything else is still checked.
typedef int (*DuckSqlUniqueKeys)(void *context, const char *table, char *out, size_t size);

typedef struct DuckSqlOutput {
  char *text;        // the statements, each ended by '\0'
  size_t size;       // bytes of text, terminators included
  int statements;    // how many statements text holds
  int params;        // how many ? markers the script has
  // For each statement, the ? markers it uses: statement k takes the script's
  // parameters first[k] to first[k] + count[k] - 1 (from 0), numbered from 1
  // within the statement (?1 for SQLite, $1 for Postgres).
  int *first, *count;
  int line, column;  // where the error is, from 1; 0 when there is none
  char error[320];   // "" on success
} DuckSqlOutput;

// Returns 1 on success. On failure out->error says why and out->text is null.
int duck_sql_translate(const char *sql, size_t length, int target, DuckSqlUniqueKeys keys, void *context,
                       DuckSqlOutput *out);
void duck_sql_release(DuckSqlOutput *out);

#ifdef __cplusplus
}
#endif
