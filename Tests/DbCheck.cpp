// Runs a DB case file (Tests/db_sql.cases) through the DB runtime on one
// database and checks every result. Used by Tests/db_sql.py:
//
//   DbCheck <cases> sqlite::memory:
//   DbCheck <cases> postgres:///duck_test
//
// A case is a header line, the SQL on the following lines, then what it must
// give:
//
//   > exec [params]       runs the SQL; "= n" is the rows it changed
//   > query [params]      "= a|b|c" lines are the rows, in order
//   > error Kind [@line:column] [params]
//                         the SQL fails with that DbError (and position)
//   > prepare             the SQL must translate and prepare
//   > begin, > commit, > rollback
//                         "= depth n" is the transaction depth afterwards
//
// "=lite " and "=pg " lines apply to one database only. Lines starting with
// '#' outside SQL are comments. "> lite ..." or "> pg ..." runs a case on one
// database only. Parameters are i:5, d:2.5, b:1, t:text (\s
// is a space), x:0aff (bytes as hex), dt:2026-01-02T03:04:05.123, and n for null.
// Values print as text; reals with %.10g, bytes as x'..', dates and times as
// "YYYY-MM-DD HH:MM:SS.fff", null as NULL.
#include "DB.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const errorNames[] = {"None",    "Retry",      "Duplicate", "ForeignKey", "NotNull",
                                         "Check",   "Connection", "Syntax",    "Other"};

static char *readFile(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  char *text = (char *)malloc((size_t)n + 1);
  fread(text, 1, (size_t)n, f);
  text[n] = 0;
  fclose(f);
  return text;
}

static long long daysOf(long long year, long long month, long long day) {
  year -= month <= 2;
  const long long era = (year >= 0 ? year : year - 399) / 400;
  const long long yoe = year - era * 400;
  const long long doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468 + 719162;
}

static void civilOf(long long days, int &year, int &month, int &day) {
  const long long z = days - 719162 + 719468;
  const long long era = (z >= 0 ? z : z - 146096) / 146097;
  const long long doe = z - era * 146097;
  const long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const long long mp = (5 * doy + 2) / 153;
  day = (int)(doy - (153 * mp + 2) / 5 + 1);
  month = (int)(mp < 10 ? mp + 3 : mp - 9);
  year = (int)(yoe + era * 400 + (month <= 2));
}

static bool addParams(DuckDbParams *params, char *list) {
  for (char *token = strtok(list, " "); token; token = strtok(nullptr, " ")) {
    if (!strcmp(token, "n")) {
      duck_db_params_null(params);
    } else if (!strncmp(token, "i:", 2)) {
      duck_db_params_long(params, strtoll(token + 2, nullptr, 10));
    } else if (!strncmp(token, "d:", 2)) {
      duck_db_params_double(params, strtod(token + 2, nullptr));
    } else if (!strncmp(token, "b:", 2)) {
      duck_db_params_bool(params, atoi(token + 2));
    } else if (!strncmp(token, "t:", 2)) {
      char text[512];
      size_t n = 0;
      for (const char *p = token + 2; *p && n < sizeof text - 1; ++p) {
        if (p[0] == '\\' && p[1] == 's') {
          text[n++] = ' ';
          ++p;
        } else {
          text[n++] = *p;
        }
      }
      duck_db_params_text(params, text, (int64_t)n);
    } else if (!strncmp(token, "x:", 2)) {
      unsigned char data[256];
      size_t n = 0;
      for (const char *p = token + 2; p[0] && p[1] && n < sizeof data; p += 2) {
        unsigned value;
        sscanf(p, "%2x", &value);
        data[n++] = (unsigned char)value;
      }
      duck_db_params_bytes(params, data, (int64_t)n);
    } else if (!strncmp(token, "dt:", 3)) {
      int y, mo, d, h, mi, s, ms = 0;
      if (sscanf(token + 3, "%d-%d-%dT%d:%d:%d.%d", &y, &mo, &d, &h, &mi, &s, &ms) < 6) return false;
      duck_db_params_datetime(params, daysOf(y, mo, d), ((h * 60LL + mi) * 60 + s) * 1000000000LL + ms * 1000000LL);
    } else {
      return false;
    }
  }
  return true;
}

// The row as "a|b|c".
static void printRow(DuckDbRows *rows, char *out, size_t size) {
  size_t used = 0;
  out[0] = 0;
  const int columns = duck_db_columns(rows);
  for (int c = 0; c < columns; ++c) {
    char value[600];
    int64_t days, nanos;
    const int kind = duck_db_column_kind(rows, c);
    if (kind == 0) {
      snprintf(value, sizeof value, "NULL");
    } else if (kind == 2) {
      snprintf(value, sizeof value, "%.10g", duck_db_get_double(rows, c));
    } else if (kind == 4) {
      int64_t n;
      const unsigned char *data = (const unsigned char *)duck_db_get_bytes(rows, c, &n);
      size_t w = (size_t)snprintf(value, sizeof value, "x'");
      for (int64_t i = 0; i < n && w + 4 < sizeof value; ++i) w += (size_t)snprintf(value + w, sizeof value - w, "%02x", data[i]);
      snprintf(value + w, sizeof value - w, "'");
    } else if ((kind == 3 || kind == 5) && duck_db_get_datetime(rows, c, &days, &nanos)) {
      int y, mo, d;
      civilOf(days, y, mo, d);
      const long long ms = nanos / 1000000;
      snprintf(value, sizeof value, "%04d-%02d-%02d %02lld:%02lld:%02lld.%03lld", y, mo, d, ms / 3600000, ms / 60000 % 60,
               ms / 1000 % 60, ms % 1000);
    } else {
      int64_t n;
      const char *text = duck_db_get_text(rows, c, &n);
      snprintf(value, sizeof value, "%.*s", (int)n, text);
    }
    used += (size_t)snprintf(out + used, used < size ? size - used : 0, "%s%s", c ? "|" : "", value);
  }
}

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: DbCheck <cases> <connection>\n");
    return 2;
  }
  char *cases = readFile(argv[1]);
  if (!cases) {
    fprintf(stderr, "cannot read %s\n", argv[1]);
    return 2;
  }
  DuckDbConnection *db = duck_db_open(argv[2], (int64_t)strlen(argv[2]));
  if (!duck_db_is_open(db)) {
    int64_t n;
    fprintf(stderr, "cannot open %s: %s\n", argv[2], duck_db_message(db, &n));
    return 2;
  }
  const bool lite = duck_db_driver(db) == 1;
  const char *mine = lite ? "=lite " : "=pg ";
  const char *other = lite ? "=pg " : "=lite ";

  // Split into lines.
  int lineCount = 1;
  for (char *p = cases; *p; ++p) lineCount += *p == '\n';
  char **lines = (char **)calloc((size_t)lineCount, sizeof(char *));
  int n = 0;
  for (char *p = cases; p;) {
    lines[n++] = p;
    char *end = strchr(p, '\n');
    if (end) {
      *end = 0;
      if (end > p && end[-1] == '\r') end[-1] = 0;
    }
    p = end ? end + 1 : nullptr;
  }

  int checked = 0, failures = 0;
  DuckDbParams *params = duck_db_params_create();
  for (int i = 0; i < n;) {
    if (lines[i][0] != '>') {
      ++i;
      continue;
    }
    const int headerLine = i + 1;
    char header[600];
    snprintf(header, sizeof header, "%s", lines[i] + 1);
    ++i;
    char sql[8192];
    size_t sqlSize = 0;
    while (i < n && lines[i][0] != '=' && lines[i][0] != '>') {
      if (lines[i][0] != '#') sqlSize += (size_t)snprintf(sql + sqlSize, sizeof sql - sqlSize, "%s\n", lines[i]);
      ++i;
    }
    const char *expected[256];
    int expectedCount = 0;
    while (i < n && lines[i][0] == '=') {
      if (!strncmp(lines[i], "= ", 2) || !strcmp(lines[i], "="))
        expected[expectedCount++] = lines[i][1] ? lines[i] + 2 : "";
      else if (!strncmp(lines[i], mine, strlen(mine)))
        expected[expectedCount++] = lines[i] + strlen(mine);
      else if (strncmp(lines[i], other, strlen(other)))
        fprintf(stderr, "line %d: unknown expectation %s\n", i + 1, lines[i]);
      ++i;
    }
    while (sqlSize && sql[sqlSize - 1] == '\n') sql[--sqlSize] = 0;

    char command[32] = "", rest[600] = "";
    sscanf(header, " %31s %599[^\n]", command, rest);
    // "> lite ..." and "> pg ..." run on that database only.
    if (!strcmp(command, "lite") || !strcmp(command, "pg")) {
      if (strcmp(command, lite ? "lite" : "pg")) continue;
      char shifted[600];
      snprintf(shifted, sizeof shifted, "%s", rest);
      command[0] = rest[0] = 0;
      sscanf(shifted, " %31s %599[^\n]", command, rest);
    }
    duck_db_params_clear(params);
    char actual[256][700];
    int actualCount = 0;
    char problem[1600] = "";
    ++checked;

    char kind[32] = "";
    int wantLine = 0, wantColumn = 0;
    char *paramText = rest;
    if (!strcmp(command, "error")) {
      int used = 0;
      sscanf(rest, "%31s%n", kind, &used);
      paramText = rest + used;
      while (*paramText == ' ') ++paramText;
      if (*paramText == '@') {
        sscanf(paramText, "@%d:%d%n", &wantLine, &wantColumn, &used);
        paramText += used;
      }
    }
    if (!addParams(params, paramText)) {
      printf("FAIL line %d: bad parameters\n", headerLine);
      ++failures;
      continue;
    }

    if (!strcmp(command, "exec") || !strcmp(command, "error")) {
      bool query = !strcmp(command, "error") && (!strncmp(sql, "SELECT", 6) || !strncmp(sql, "select", 6));
      int error = 0, line = 0, column = 0;
      char message[500] = "";
      if (query) {
        DuckDbRows *rows = duck_db_query(db, sql, (int64_t)sqlSize, params);
        while (duck_db_next(rows)) {
        }
        error = duck_db_rows_error(rows);
        line = duck_db_rows_line(rows);
        column = duck_db_rows_column(rows);
        int64_t size;
        const char *m = duck_db_rows_message(rows, &size);
        snprintf(message, sizeof message, "%.*s", (int)size, m);
        duck_db_rows_close(rows);
      } else {
        const int64_t changed = duck_db_execute(db, sql, (int64_t)sqlSize, params);
        if (changed < 0) {
          error = duck_db_error(db);
          line = duck_db_line(db);
          column = duck_db_column(db);
          int64_t size;
          const char *m = duck_db_message(db, &size);
          snprintf(message, sizeof message, "%.*s", (int)size, m);
        } else {
          snprintf(actual[actualCount++], 700, "%lld", (long long)changed);
        }
      }
      if (!strcmp(command, "error")) {
        if (!error || strcmp(errorNames[error], kind) || (wantLine && (line != wantLine || column != wantColumn)))
          snprintf(problem, sizeof problem, "wanted %s @%d:%d, got %s @%d:%d: %s", kind, wantLine, wantColumn,
                   errorNames[error], line, column, message);
        actualCount = 0;
        // "= text": the message must contain it.
        for (int e = 0; e < expectedCount && !problem[0]; ++e)
          if (!strstr(message, expected[e])) snprintf(problem, sizeof problem, "message lacks \"%s\": %s", expected[e], message);
        expectedCount = 0;
      } else if (error) {
        snprintf(problem, sizeof problem, "%s @%d:%d: %s", errorNames[error], line, column, message);
      }
    } else if (!strcmp(command, "query")) {
      DuckDbRows *rows = duck_db_query(db, sql, (int64_t)sqlSize, params);
      while (duck_db_next(rows) && actualCount < 256) printRow(rows, actual[actualCount++], 700);
      if (duck_db_failed(rows)) {
        int64_t size;
        const char *m = duck_db_rows_message(rows, &size);
        snprintf(problem, sizeof problem, "%s @%d:%d: %.*s", errorNames[duck_db_rows_error(rows)],
                 duck_db_rows_line(rows), duck_db_rows_column(rows), (int)size, m);
      }
      duck_db_rows_close(rows);
    } else if (!strcmp(command, "prepare")) {
      if (!duck_db_prepare(db, sql, (int64_t)sqlSize)) {
        int64_t size;
        const char *m = duck_db_message(db, &size);
        snprintf(problem, sizeof problem, "%s @%d:%d: %.*s", errorNames[duck_db_error(db)], duck_db_line(db),
                 duck_db_column(db), (int)size, m);
      }
    } else if (!strcmp(command, "begin") || !strcmp(command, "commit") || !strcmp(command, "rollback")) {
      const int ok = command[0] == 'b' ? duck_db_begin(db) : command[0] == 'c' ? duck_db_commit(db) : duck_db_rollback(db);
      if (!ok) {
        int64_t size;
        const char *m = duck_db_message(db, &size);
        snprintf(problem, sizeof problem, "%s failed: %.*s", command, (int)size, m);
      }
      snprintf(actual[actualCount++], 700, "depth %d", duck_db_depth(db));
    } else {
      snprintf(problem, sizeof problem, "unknown command %s", command);
    }

    if (!problem[0] && strcmp(command, "prepare")) {
      // exec without expectations only has to succeed.
      const bool check = strcmp(command, "exec") || expectedCount;
      if (check && actualCount != expectedCount) snprintf(problem, sizeof problem, "%d rows, wanted %d", actualCount, expectedCount);
      for (int r = 0; check && r < actualCount && r < expectedCount && !problem[0]; ++r)
        if (strcmp(actual[r], expected[r]))
          snprintf(problem, sizeof problem, "row %d is \"%s\", wanted \"%s\"", r + 1, actual[r], expected[r]);
    }
    if (problem[0]) {
      ++failures;
      printf("FAIL line %d (%s):\n  %s\n  SQL: %s\n", headerLine, lite ? "sqlite" : "postgres", problem, sql);
      for (int r = 0; r < actualCount; ++r) printf("  got: %s\n", actual[r]);
    }
  }
  duck_db_params_release(params);
  duck_db_close(db);
  printf("%s: %d of %d cases passed\n", lite ? "sqlite" : "postgres", checked - failures, checked);
  return failures ? 1 : 0;
}
