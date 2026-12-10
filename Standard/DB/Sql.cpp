// DB SQL translator: MySQL syntax in, SQLite or Postgres out. See Sql.h.
//
// The script is tokenized once, then each statement is rewritten token by
// token. Statements whose shape differs between databases (CREATE TABLE,
// INSERT, ALTER TABLE, DROP INDEX) are parsed into their parts first; the
// rest only need local rewrites: names, literals, parameters, operators and
// function calls.
#include "Sql.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

// ---------------------------------------------------------------- buffers --

struct Buffer {
  char *data = nullptr;
  size_t size = 0, capacity = 0;
  bool broken = false;
};

void append(Buffer &b, const char *text, size_t length) {
  if (b.broken) return;
  if (b.size + length + 1 > b.capacity) {
    size_t capacity = b.capacity ? b.capacity * 2 : 256;
    while (capacity < b.size + length + 1) capacity *= 2;
    char *grown = (char *)realloc(b.data, capacity);
    if (!grown) {
      b.broken = true;
      return;
    }
    b.data = grown;
    b.capacity = capacity;
  }
  memcpy(b.data + b.size, text, length);
  b.size += length;
  b.data[b.size] = 0;
}

void append(Buffer &b, const char *text) { append(b, text, strlen(text)); }

char upper(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 32) : c; }
char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

// ----------------------------------------------------------------- tokens --

enum Kind { Word, Quoted, String, Hex, Number, Param, Op, Open, Close, Comma, Dot, Semi };

struct Token {
  Kind kind;
  const char *at;   // in the script
  int length;
  int line, column;
  size_t value;     // String, Quoted, Hex: offset of the decoded text in State::values
  int valueLength;
  int param;        // Param: its number, from 1
};

struct Range {
  int from, to;
};

struct State {
  const char *sql;
  size_t length;
  int target;
  DuckSqlUniqueKeys keys;
  void *context;
  DuckSqlOutput *out;

  Token *tokens = nullptr;
  int count = 0, capacity = 0;
  Buffer values;  // decoded strings and names
  Buffer text;    // the statements being written
  Buffer later;   // statements that follow the current one (CREATE INDEX)
  int statements = 0, laterCount = 0;
  bool failed = false;
  Buffer ranges;  // per statement: first parameter and count, as two ints
  int firstParam = 0, paramCount = 0;  // the current statement's

  // Per statement.
  int depth = 0;
  bool noLimit = false;           // UPDATE and DELETE: no LIMIT or ORDER BY at the top
  bool upsert = false;            // inside ON DUPLICATE KEY UPDATE
  const Token *rowAlias = nullptr;  // INSERT ... VALUES (...) AS alias
  const Token *upsertTable = nullptr;  // Postgres: bare columns in the upsert mean this table's row
  int upsertStart = 0;
};

bool sqlite(const State &s) { return s.target == DUCK_SQL_SQLITE; }

void fail(State &s, int line, int column, const char *format, ...) {
  if (s.failed) return;
  s.failed = true;
  s.out->line = line;
  s.out->column = column;
  va_list list;
  va_start(list, format);
  vsnprintf(s.out->error, sizeof s.out->error, format, list);
  va_end(list);
}

void fail(State &s, const Token &t, const char *format, ...) {
  if (s.failed) return;
  char message[sizeof s.out->error];
  va_list list;
  va_start(list, format);
  vsnprintf(message, sizeof message, format, list);
  va_end(list);
  fail(s, t.line, t.column, "%s", message);
}

// The end of the script: errors about something missing point here.
void failAtEnd(State &s, int to, const char *format, const char *what) {
  const Token *last = to > 0 ? &s.tokens[to - 1] : nullptr;
  if (last)
    fail(s, last->line, last->column + last->length, format, what);
  else
    fail(s, 1, 1, format, what);
}

bool push(State &s, const Token &t) {
  if (s.count == s.capacity) {
    int capacity = s.capacity ? s.capacity * 2 : 64;
    Token *grown = (Token *)realloc(s.tokens, sizeof(Token) * (size_t)capacity);
    if (!grown) return false;
    s.tokens = grown;
    s.capacity = capacity;
  }
  s.tokens[s.count++] = t;
  return true;
}

bool letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || (unsigned char)c >= 128; }
bool digit(char c) { return c >= '0' && c <= '9'; }
bool hexDigit(char c) { return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// Reads the whole script into tokens. MySQL rules: '...' and "..." are
// strings with backslash escapes, `...` is a name, -- needs a space after it,
// and # starts a comment too.
bool tokenize(State &s) {
  const char *p = s.sql, *end = s.sql + s.length;
  int line = 1;
  const char *lineStart = p;
  int params = 0;

  while (p < end) {
    char c = *p;
    int column = (int)(p - lineStart) + 1;

    if (c == '\n') {
      ++p;
      ++line;
      lineStart = p;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
      ++p;
      continue;
    }
    if (c == '#' || (c == '-' && p + 1 < end && p[1] == '-' && (p + 2 == end || (unsigned char)p[2] <= ' '))) {
      while (p < end && *p != '\n') ++p;
      continue;
    }
    if (c == '/' && p + 1 < end && p[1] == '*') {
      if (p + 2 < end && p[2] == '!') {
        fail(s, line, column, "MySQL version comments (/*! ... */) are not supported");
        return false;
      }
      const char *q = p + 2;
      while (q + 1 < end && !(q[0] == '*' && q[1] == '/')) {
        if (*q == '\n') {
          ++line;
          lineStart = q + 1;
        }
        ++q;
      }
      if (q + 1 >= end) {
        fail(s, line, column, "this comment is not closed");
        return false;
      }
      p = q + 2;
      continue;
    }

    Token t{};
    t.at = p;
    t.line = line;
    t.column = column;

    bool hexString = (c == 'x' || c == 'X') && p + 1 < end && p[1] == '\'';
    bool national = (c == 'n' || c == 'N') && p + 1 < end && p[1] == '\'';

    if (hexString) {
      const char *q = p + 2;
      t.kind = Hex;
      t.value = s.values.size;
      while (q < end && hexDigit(*q)) ++q;
      if (q >= end || *q != '\'' || (q - (p + 2)) % 2) {
        fail(s, line, column, "a hex literal needs an even number of hex digits between X' and '");
        return false;
      }
      append(s.values, p + 2, (size_t)(q - (p + 2)));
      t.valueLength = (int)(q - (p + 2));
      p = q + 1;
    } else if (c == '0' && p + 1 < end && (p[1] == 'x' || p[1] == 'X') && p + 2 < end && hexDigit(p[2])) {
      const char *q = p + 2;
      while (q < end && hexDigit(*q)) ++q;
      t.kind = Hex;
      t.value = s.values.size;
      if ((q - (p + 2)) % 2) append(s.values, "0");
      append(s.values, p + 2, (size_t)(q - (p + 2)));
      t.valueLength = (int)(s.values.size - t.value);
      p = q;
    } else if ((c == 'b' || c == 'B') && p + 1 < end && p[1] == '\'') {
      fail(s, line, column, "bit literals (b'...') are not supported: write a number");
      return false;
    } else if (c == '\'' || c == '"' || c == '`' || national) {
      if (national) ++p;
      char quote = *p;
      const char *q = p + 1;
      t.kind = quote == '`' ? Quoted : String;
      t.value = s.values.size;
      for (;;) {
        if (q >= end) {
          fail(s, line, column, quote == '`' ? "this name is not closed" : "this string is not closed");
          return false;
        }
        if (*q == quote) {
          if (q + 1 < end && q[1] == quote) {
            append(s.values, q, 1);
            q += 2;
            continue;
          }
          break;
        }
        if (*q == '\\' && quote != '`' && q + 1 < end) {
          char e = q[1];
          const char *with = nullptr;
          switch (e) {
          case '0':
            fail(s, line, (int)(q - lineStart) + 1, "a string cannot hold a zero character (\\0); use BLOB data");
            return false;
          case 'n': with = "\n"; break;
          case 'r': with = "\r"; break;
          case 't': with = "\t"; break;
          case 'b': with = "\b"; break;
          case 'Z': with = "\x1A"; break;
          case '%': with = "\\%"; break;  // MySQL keeps these two for LIKE
          case '_': with = "\\_"; break;
          default: append(s.values, q + 1, 1); break;
          }
          if (with) append(s.values, with);
          if (e == '\n') {
            ++line;
            lineStart = q + 2;
          }
          q += 2;
          continue;
        }
        if (*q == '\n') {
          ++line;
          lineStart = q + 1;
        }
        append(s.values, q, 1);
        ++q;
      }
      t.valueLength = (int)(s.values.size - t.value);
      p = q + 1;
      if (t.kind == Quoted && t.valueLength == 0) {
        fail(s, t.line, t.column, "a name cannot be empty");
        return false;
      }
    } else if (digit(c) || (c == '.' && p + 1 < end && digit(p[1]))) {
      const char *q = p;
      while (q < end && digit(*q)) ++q;
      if (q < end && *q == '.') {
        ++q;
        while (q < end && digit(*q)) ++q;
      }
      if (q < end && (*q == 'e' || *q == 'E')) {
        const char *r = q + 1;
        if (r < end && (*r == '+' || *r == '-')) ++r;
        if (r < end && digit(*r)) {
          q = r;
          while (q < end && digit(*q)) ++q;
        }
      }
      if (q < end && letter(*q)) {
        fail(s, line, column, "names cannot start with a digit; quote it with backticks");
        return false;
      }
      t.kind = Number;
      p = q;
    } else if (letter(c)) {
      const char *q = p;
      while (q < end && (letter(*q) || digit(*q))) ++q;
      t.kind = Word;
      p = q;
    } else if (c == '?') {
      t.kind = Param;
      t.param = ++params;
      ++p;
    } else if (c == '(') {
      t.kind = Open;
      ++p;
    } else if (c == ')') {
      t.kind = Close;
      ++p;
    } else if (c == ',') {
      t.kind = Comma;
      ++p;
    } else if (c == '.') {
      t.kind = Dot;
      ++p;
    } else if (c == ';') {
      t.kind = Semi;
      ++p;
    } else {
      static const char *const ops[] = {"<=>", "<=", ">=", "<>", "!=", "||", "&&", "<<", ">>", ":=", "->>", "->",
                                         "+",   "-",  "*",  "/",  "%",  "=",  "<",  ">",  "!",  "~",  "&",   "|",
                                         "^"};
      t.kind = Op;
      for (const char *op : ops) {
        size_t n = strlen(op);
        if ((size_t)(end - p) >= n && memcmp(p, op, n) == 0) {
          p += n;
          break;
        }
      }
      if (p == t.at) {
        fail(s, line, column, "unexpected character '%c'", c);
        return false;
      }
    }
    t.length = (int)(p - t.at);
    if (!push(s, t)) {
      fail(s, 1, 1, "out of memory");
      return false;
    }
  }
  s.out->params = params;
  return !s.values.broken;
}

// ------------------------------------------------------------- inspection --

bool is(const Token &t, const char *word) {
  if (t.kind != Word) return false;
  size_t n = strlen(word);
  if ((size_t)t.length != n) return false;
  for (size_t i = 0; i < n; ++i)
    if (upper(t.at[i]) != word[i]) return false;
  return true;
}

bool is(const State &s, int i, int to, const char *word) { return i < to && is(s.tokens[i], word); }

bool op(const Token &t, const char *text) {
  return t.kind == Op && (size_t)t.length == strlen(text) && memcmp(t.at, text, (size_t)t.length) == 0;
}

bool kind(const State &s, int i, int to, Kind k) { return i < to && s.tokens[i].kind == k; }

bool name(const State &s, int i, int to) { return kind(s, i, to, Word) || kind(s, i, to, Quoted); }

// Writes the token's lowercase name into out.
void nameOf(const State &s, const Token &t, char *out, size_t size) {
  const char *from = t.kind == Quoted ? s.values.data + t.value : t.at;
  size_t n = t.kind == Quoted ? (size_t)t.valueLength : (size_t)t.length;
  if (n >= size) n = size - 1;
  for (size_t i = 0; i < n; ++i) out[i] = lower(from[i]);
  out[n] = 0;
}

bool sameName(const State &s, const Token &a, const Token &b) {
  char x[128], y[128];
  nameOf(s, a, x, sizeof x);
  nameOf(s, b, y, sizeof y);
  return strcmp(x, y) == 0;
}

// The index of the ')' that closes the '(' at `open`, or -1.
int closing(State &s, int open, int to) {
  int depth = 0;
  for (int i = open; i < to; ++i) {
    if (s.tokens[i].kind == Open) ++depth;
    if (s.tokens[i].kind == Close && --depth == 0) return i;
  }
  fail(s, s.tokens[open], "this parenthesis is not closed");
  return -1;
}

// The first top-level token in [from, to) that is the word, or -1.
int findWord(State &s, int from, int to, const char *word) {
  int depth = 0;
  for (int i = from; i < to; ++i) {
    if (s.tokens[i].kind == Open) ++depth;
    if (s.tokens[i].kind == Close) --depth;
    if (!depth && is(s.tokens[i], word)) return i;
  }
  return -1;
}

// Splits [from, to) at top-level commas.
int split(State &s, int from, int to, Range *parts, int most) {
  int n = 0, depth = 0, start = from;
  for (int i = from; i <= to; ++i) {
    if (i < to && s.tokens[i].kind == Open) ++depth;
    if (i < to && s.tokens[i].kind == Close) --depth;
    if (i == to || (!depth && s.tokens[i].kind == Comma)) {
      if (i == start) {
        if (from == to) return 0;
        fail(s, i < to ? s.tokens[i] : s.tokens[to - 1], "something is missing before this comma");
        return -1;
      }
      if (n == most) {
        fail(s, s.tokens[start], "too many items in this list");
        return -1;
      }
      parts[n++] = {start, i};
      start = i + 1;
    }
  }
  return n;
}

// One operand: a literal, parameter, name (with dots), call or parenthesized group.
int primaryEnd(State &s, int i, int to) {
  if (i >= to) return i;
  const Token &t = s.tokens[i];
  if (t.kind == Open) {
    int c = closing(s, i, to);
    return c < 0 ? to : c + 1;
  }
  if (op(t, "-") || op(t, "+")) return primaryEnd(s, i + 1, to);
  if (t.kind == Word || t.kind == Quoted) {
    int j = i + 1;
    if (t.kind == Word && kind(s, j, to, Open)) {
      int c = closing(s, j, to);
      return c < 0 ? to : c + 1;
    }
    while (kind(s, j, to, Dot) && (name(s, j + 1, to) || (j + 1 < to && op(s.tokens[j + 1], "*")))) j += 2;
    return j;
  }
  return i + 1;
}

// ---------------------------------------------------------------- writing --

void space(State &s) {
  if (!s.text.size) return;
  char c = s.text.data[s.text.size - 1];
  if (c == ' ' || c == '(' || c == '.' || c == 0) return;
  append(s.text, " ");
}

void put(State &s, const char *text) { append(s.text, text); }

void word(State &s, const char *text) {
  space(s);
  put(s, text);
}

void quoteName(State &s, const char *lowered) {
  space(s);
  put(s, "\"");
  for (const char *p = lowered; *p; ++p) {
    if (*p == '"')
      put(s, "\"\"");
    else
      append(s.text, p, 1);
  }
  put(s, "\"");
}

void putName(State &s, const Token &t);

// In ON DUPLICATE KEY UPDATE a bare column means the existing row, as in MySQL;
// Postgres calls it ambiguous next to `excluded`, so it gets the table's name.
// Assignment targets stay bare: Postgres refuses them qualified.
void upsertColumn(State &s, int i, int to) {
  const Token &t = s.tokens[i];
  bool qualified = (i > s.upsertStart && s.tokens[i - 1].kind == Dot) || kind(s, i + 1, to, Dot);
  bool target = !s.depth && (i == s.upsertStart || s.tokens[i - 1].kind == Comma) && i + 1 < to &&
                op(s.tokens[i + 1], "=");
  if (s.upsertTable && !qualified && !target) {
    putName(s, *s.upsertTable);
    put(s, ".");
  }
  putName(s, t);
}

void putName(State &s, const Token &t) {
  char lowered[256];
  const char *from = t.kind == Quoted ? s.values.data + t.value : t.at;
  int n = t.kind == Quoted ? t.valueLength : t.length;
  if (n >= (int)sizeof lowered) {
    fail(s, t, "this name is longer than 255 bytes");
    return;
  }
  for (int i = 0; i < n; ++i) lowered[i] = lower(from[i]);
  lowered[n] = 0;
  quoteName(s, lowered);
}

void putString(State &s, const char *data, int length) {
  space(s);
  put(s, "'");
  for (int i = 0; i < length; ++i) {
    if (data[i] == '\'')
      put(s, "''");
    else
      append(s.text, data + i, 1);
  }
  put(s, "'");
}

void putUpper(State &s, const Token &t) {
  char text[64];
  int n = t.length < 63 ? t.length : 63;
  for (int i = 0; i < n; ++i) text[i] = upper(t.at[i]);
  text[n] = 0;
  word(s, text);
}

// Ends the current statement; statements queued in `later` follow it.
void finishStatement(State &s) {
  while (s.text.size && s.text.data[s.text.size - 1] == ' ') s.text.data[--s.text.size] = 0;
  append(s.text, "", 1);
  ++s.statements;
  int range[2] = {s.firstParam, s.paramCount};
  append(s.ranges, (const char *)range, sizeof range);
  if (s.later.size) {
    append(s.text, s.later.data, s.later.size);
    s.statements += s.laterCount;
    int none[2] = {0, 0};
    for (int k = 0; k < s.laterCount; ++k) append(s.ranges, (const char *)none, sizeof none);
    s.later.size = 0;
    s.laterCount = 0;
  }
}

// ------------------------------------------------------------ expressions --

// Words that keep their meaning as SQL syntax. Everything else is a name,
// written lowercase and quoted, so names that are reserved on one database
// only (user, offset) still work.
const char *const keywords[] = {
    "ACTION",    "ADD",       "ALL",       "ALTER",     "AND",       "ANY",       "AS",        "ASC",
    "BEGIN",     "BETWEEN",   "BY",        "CASCADE",   "CASE",      "CHECK",     "COLUMN",    "COMMIT",
    "CONSTRAINT", "CREATE",   "CROSS",     "CURRENT",   "DEFAULT",   "DELETE",    "DESC",      "DISTINCT",
    "DROP",      "ELSE",      "END",       "ESCAPE",    "EXCEPT",    "EXISTS",    "FALSE",     "FIRST",
    "FOLLOWING", "FOR",       "FOREIGN",   "FROM",      "FULL",      "GROUP",     "HAVING",    "IF",
    "IN",        "INDEX",     "INNER",     "INSERT",    "INTERSECT", "INTO",      "IS",        "JOIN",
    "KEY",       "LAST",      "LEFT",      "LIKE",      "LIMIT",     "NATURAL",   "NO",        "NOT",
    "NOWAIT",    "NULL",      "NULLS",     "OF",        "OFFSET",    "ON",        "OR",        "ORDER",
    "OUTER",     "OVER",      "PARTITION", "PRECEDING", "PRIMARY",   "RANGE",     "RECURSIVE", "REFERENCES",
    "RELEASE",   "RENAME",    "RESTRICT",  "RIGHT",     "ROLLBACK",  "ROW",       "ROWS",      "SAVEPOINT",
    "SELECT",    "SET",       "SHARE",     "SKIP",      "LOCKED",    "SOME",      "TABLE",     "THEN",
    "TO",        "TRUE",      "UNBOUNDED", "UNION",     "UNIQUE",    "UPDATE",    "USING",     "VALUES",
    "VIEW",      "WHEN",      "WHERE",     "WINDOW",    "WITH",      "TEMPORARY",
};

bool keyword(const Token &t) {
  for (const char *k : keywords)
    if (is(t, k)) return true;
  return false;
}

// MySQL words with no counterpart, and what to write instead.
struct Unsupported {
  const char *word, *hint;
};
const Unsupported unsupported[] = {
    {"XOR", "write (a OR b) AND NOT (a AND b)"},
    {"BINARY", "text already compares exactly"},
    {"INTERVAL", "use DATE_ADD or DATE_SUB"},
    {"STRAIGHT_JOIN", "write JOIN"},
    {"SQL_CALC_FOUND_ROWS", "run a COUNT(*) query"},
    {"HIGH_PRIORITY", "leave it out"},
    {"LOW_PRIORITY", "leave it out"},
    {"DELAYED", "leave it out"},
    {"SOUNDS", "it has no counterpart"},
    {"MATCH", "full-text search has no common form"},
    {"COLLATE", "text compares exactly; use LOWER() for case-insensitive comparison"},
};

int expression(State &s, int i, int to);

void range(State &s, int from, int to) {
  int i = from;
  while (i < to && !s.failed) i = expression(s, i, to);
}

void range(State &s, Range r) { range(s, r.from, r.to); }

const char *const sqliteNow = "strftime('%Y-%m-%d %H:%M:%f', 'now')";
const char *const sqliteStamp = "strftime('%Y-%m-%d %H:%M:%f', ";
const char *const postgresNow = "(NOW() AT TIME ZONE 'UTC')";

// Templates: %1..%9 are arguments, %* all of them joined by commas, %% a percent.
struct Function {
  const char *name;
  int least, most;  // argument counts; most -1 means any
  const char *sqlite, *postgres;
};

const Function functions[] = {
    {"COUNT", 1, 1, "count(%*)", "count(%*)"},
    {"SUM", 1, 1, "sum(%*)", "sum(%*)"},
    {"AVG", 1, 1, "avg(%*)", "avg(%*)"},
    {"MIN", 1, 1, "min(%*)", "min(%*)"},
    {"MAX", 1, 1, "max(%*)", "max(%*)"},
    {"COALESCE", 1, -1, "coalesce(%*)", "coalesce(%*)"},
    {"IFNULL", 2, 2, "coalesce(%1, %2)", "coalesce(%1, %2)"},
    {"NULLIF", 2, 2, "nullif(%1, %2)", "nullif(%1, %2)"},
    {"IF", 3, 3, "(CASE WHEN %1 THEN %2 ELSE %3 END)", "(CASE WHEN %1 THEN %2 ELSE %3 END)"},
    {"GREATEST", 2, -1, "max(%*)", "greatest(%*)"},
    {"LEAST", 2, -1, "min(%*)", "least(%*)"},
    {"CONCAT_WS", 2, -1, "concat_ws(%*)", "concat_ws(%*)"},
    {"LOWER", 1, 1, "lower(%1)", "lower(%1)"},
    {"LCASE", 1, 1, "lower(%1)", "lower(%1)"},
    {"UPPER", 1, 1, "upper(%1)", "upper(%1)"},
    {"UCASE", 1, 1, "upper(%1)", "upper(%1)"},
    {"TRIM", 1, 1, "trim(%1)", "trim(%1)"},
    {"LTRIM", 1, 1, "ltrim(%1)", "ltrim(%1)"},
    {"RTRIM", 1, 1, "rtrim(%1)", "rtrim(%1)"},
    {"LENGTH", 1, 1, "length(CAST(%1 AS BLOB))", "octet_length(%1)"},
    {"OCTET_LENGTH", 1, 1, "length(CAST(%1 AS BLOB))", "octet_length(%1)"},
    {"CHAR_LENGTH", 1, 1, "length(%1)", "char_length(%1)"},
    {"CHARACTER_LENGTH", 1, 1, "length(%1)", "char_length(%1)"},
    {"SUBSTRING", 2, 3, "substr(%*)", "substr(%*)"},
    {"SUBSTR", 2, 3, "substr(%*)", "substr(%*)"},
    {"MID", 3, 3, "substr(%*)", "substr(%*)"},
    {"REPLACE", 3, 3, "replace(%*)", "replace(%*)"},
    {"LEFT", 2, 2, "substr(%1, 1, %2)", "left(%1, %2)"},
    {"RIGHT", 2, 2, "(CASE WHEN %2 > 0 THEN substr(%1, -(%2)) ELSE '' END)", "right(%1, %2)"},
    {"LOCATE", 2, 2, "instr(%2, %1)", "strpos(%2, %1)"},
    {"INSTR", 2, 2, "instr(%1, %2)", "strpos(%1, %2)"},
    {"REPEAT", 2, 2, "replace(hex(zeroblob(%2)), '00', %1)", "repeat(%1, %2)"},
    {"ABS", 1, 1, "abs(%1)", "abs(%1)"},
    {"SIGN", 1, 1, "sign(%1)", "sign(%1)"},
    {"ROUND", 1, 1, "round(%1)", "round(%1)"},
    {"ROUND", 2, 2, "round(%1, %2)", "round(CAST(%1 AS NUMERIC), %2)"},
    {"CEIL", 1, 1, "ceil(%1)", "ceil(%1)"},
    {"CEILING", 1, 1, "ceil(%1)", "ceil(%1)"},
    {"FLOOR", 1, 1, "floor(%1)", "floor(%1)"},
    {"SQRT", 1, 1, "sqrt(%1)", "sqrt(%1)"},
    {"EXP", 1, 1, "exp(%1)", "exp(%1)"},
    {"LN", 1, 1, "ln(%1)", "ln(%1)"},
    {"LOG10", 1, 1, "log10(%1)", "log10(%1)"},
    {"PI", 0, 0, "pi()", "pi()"},
    {"POW", 2, 2, "pow(%1, %2)", "power(%1, %2)"},
    {"POWER", 2, 2, "pow(%1, %2)", "power(%1, %2)"},
    {"MOD", 2, 2, "(%1 %% %2)", "mod(%1, %2)"},
    {"RAND", 0, 0, "(random() / 18446744073709551616.0 + 0.5)", "random()"},
    {"LAST_INSERT_ID", 0, 0, "last_insert_rowid()", "lastval()"},
    {"NOW", 0, 0, nullptr, nullptr},  // see clock()
    {"CURRENT_TIMESTAMP", 0, 0, nullptr, nullptr},
    {"UTC_TIMESTAMP", 0, 0, nullptr, nullptr},
    {"LOCALTIMESTAMP", 0, 0, nullptr, nullptr},
    {"SYSDATE", 0, 0, nullptr, nullptr},
    {"CURDATE", 0, 0, "date('now')", "CAST(NOW() AT TIME ZONE 'UTC' AS DATE)"},
    {"CURRENT_DATE", 0, 0, "date('now')", "CAST(NOW() AT TIME ZONE 'UTC' AS DATE)"},
    {"UTC_DATE", 0, 0, "date('now')", "CAST(NOW() AT TIME ZONE 'UTC' AS DATE)"},
    {"DATE", 1, 1, "date(%1)", "CAST(%1 AS DATE)"},
    {"YEAR", 1, 1, "CAST(strftime('%%Y', %1) AS INTEGER)", "CAST(EXTRACT(YEAR FROM %1) AS INTEGER)"},
    {"MONTH", 1, 1, "CAST(strftime('%%m', %1) AS INTEGER)", "CAST(EXTRACT(MONTH FROM %1) AS INTEGER)"},
    {"DAY", 1, 1, "CAST(strftime('%%d', %1) AS INTEGER)", "CAST(EXTRACT(DAY FROM %1) AS INTEGER)"},
    {"DAYOFMONTH", 1, 1, "CAST(strftime('%%d', %1) AS INTEGER)", "CAST(EXTRACT(DAY FROM %1) AS INTEGER)"},
    {"HOUR", 1, 1, "CAST(strftime('%%H', %1) AS INTEGER)", "CAST(EXTRACT(HOUR FROM %1) AS INTEGER)"},
    {"MINUTE", 1, 1, "CAST(strftime('%%M', %1) AS INTEGER)", "CAST(EXTRACT(MINUTE FROM %1) AS INTEGER)"},
    {"SECOND", 1, 1, "CAST(strftime('%%S', %1) AS INTEGER)", "CAST(floor(EXTRACT(SECOND FROM %1)) AS INTEGER)"},
    {"UNIX_TIMESTAMP", 0, 0, "unixepoch('now')", "CAST(floor(EXTRACT(EPOCH FROM NOW())) AS BIGINT)"},
    {"UNIX_TIMESTAMP", 1, 1, "unixepoch(%1)", "CAST(floor(EXTRACT(EPOCH FROM CAST(%1 AS TIMESTAMP))) AS BIGINT)"},
    {"FROM_UNIXTIME", 1, 1, "strftime('%%Y-%%m-%%d %%H:%%M:%%f', %1, 'unixepoch')",
     "(to_timestamp(%1) AT TIME ZONE 'UTC')"},
    {"DATEDIFF", 2, 2, "CAST(julianday(date(%1)) - julianday(date(%2)) AS INTEGER)",
     "(CAST(%1 AS DATE) - CAST(%2 AS DATE))"},
    {"ROW_NUMBER", 0, 0, "row_number()", "row_number()"},
    {"RANK", 0, 0, "rank()", "rank()"},
    {"DENSE_RANK", 0, 0, "dense_rank()", "dense_rank()"},
    {"LAG", 1, 3, "lag(%*)", "lag(%*)"},
    {"LEAD", 1, 3, "lead(%*)", "lead(%*)"},
    {"FIRST_VALUE", 1, 1, "first_value(%1)", "first_value(%1)"},
    {"LAST_VALUE", 1, 1, "last_value(%1)", "last_value(%1)"},
};

bool clockWord(const Token &t) {
  return is(t, "NOW") || is(t, "CURRENT_TIMESTAMP") || is(t, "UTC_TIMESTAMP") || is(t, "LOCALTIMESTAMP") ||
         is(t, "SYSDATE");
}

void clock(State &s) { word(s, sqlite(s) ? sqliteNow : postgresNow); }

void expand(State &s, const char *pattern, const Range *args, int count) {
  space(s);
  for (const char *p = pattern; *p && !s.failed; ++p) {
    if (*p == '%' && p[1] == '%') {
      put(s, "%");
      ++p;
    } else if (*p == '%' && p[1] == '*') {
      for (int a = 0; a < count; ++a) {
        if (a) put(s, ", ");
        range(s, args[a]);
      }
      ++p;
    } else if (*p == '%' && p[1] >= '1' && p[1] <= '9') {
      put(s, "(");
      range(s, args[p[1] - '1']);
      put(s, ")");
      ++p;
    } else {
      append(s.text, p, 1);
    }
  }
}

// The unit of an INTERVAL or TIMESTAMPDIFF, in seconds; months and years
// have no fixed length.
struct Unit {
  const char *word, *sqlite;  // the SQLite date modifier
  int seconds;
};
const Unit units[] = {{"SECOND", "seconds", 1},  {"MINUTE", "minutes", 60}, {"HOUR", "hours", 3600},
                      {"DAY", "days", 86400},     {"WEEK", nullptr, 604800},  {"MONTH", "months", 0},
                      {"YEAR", "years", 0}};

const Unit *unitOf(State &s, const Token &t) {
  for (const Unit &u : units)
    if (is(t, u.word)) return &u;
  fail(s, t, "unknown time unit: use SECOND, MINUTE, HOUR, DAY, WEEK, MONTH or YEAR");
  return nullptr;
}

// DATE_ADD(d, INTERVAL n unit) and friends.
void dateAdd(State &s, const Token &call, const Range *args, int count, bool subtract) {
  if (count != 2) {
    fail(s, call, "DATE_ADD and DATE_SUB take a date and an INTERVAL");
    return;
  }
  Range amount = args[1];
  const Unit *unit = nullptr;
  if (is(s.tokens[amount.from], "INTERVAL")) {
    if (amount.to - amount.from < 3) {
      fail(s, s.tokens[amount.from], "INTERVAL needs an amount and a unit, as in INTERVAL 7 DAY");
      return;
    }
    unit = unitOf(s, s.tokens[amount.to - 1]);
    amount = {amount.from + 1, amount.to - 1};
  } else {
    unit = &units[3];  // ADDDATE(d, n) counts days
  }
  if (!unit) return;
  space(s);
  if (sqlite(s)) {
    put(s, sqliteStamp);
    put(s, "(");
    range(s, args[0]);
    put(s, "), ");
    put(s, subtract ? "(-(" : "((");
    range(s, amount);
    put(s, unit->sqlite ? ")) || ' " : ") * 7) || ' ");
    put(s, unit->sqlite ? unit->sqlite : "days");
    put(s, "')");
  } else {
    put(s, "(CAST((");
    range(s, args[0]);
    put(s, subtract ? ") AS TIMESTAMP) - (" : ") AS TIMESTAMP) + (");
    range(s, amount);
    put(s, ") * INTERVAL '1 ");
    char lowered[16];
    nameOf(s, s.tokens[0], lowered, 1);  // keeps the compiler quiet about unused helpers
    for (int i = 0; unit->word[i]; ++i) {
      lowered[i] = lower(unit->word[i]);
      lowered[i + 1] = 0;
    }
    put(s, lowered);
    put(s, "')");
  }
}

void timestampDiff(State &s, const Token &call, const Range *args, int count) {
  if (count != 3 || args[0].to - args[0].from != 1) {
    fail(s, call, "TIMESTAMPDIFF takes a unit and two dates, as in TIMESTAMPDIFF(SECOND, a, b)");
    return;
  }
  const Unit *unit = unitOf(s, s.tokens[args[0].from]);
  if (!unit) return;
  if (!unit->seconds) {
    fail(s, s.tokens[args[0].from], "TIMESTAMPDIFF counts SECOND to WEEK; months and years are not supported yet");
    return;
  }
  char divisor[24];
  snprintf(divisor, sizeof divisor, "%d", unit->seconds);
  space(s);
  if (sqlite(s)) {
    put(s, "CAST((unixepoch((");
    range(s, args[2]);
    put(s, "), 'subsec') - unixepoch((");
    range(s, args[1]);
    put(s, "), 'subsec')) / ");
    put(s, divisor);
    put(s, " AS INTEGER)");
  } else {
    put(s, "CAST(trunc(EXTRACT(EPOCH FROM (CAST((");
    range(s, args[2]);
    put(s, ") AS TIMESTAMP) - CAST((");
    range(s, args[1]);
    put(s, ") AS TIMESTAMP))) / ");
    put(s, divisor);
    put(s, ") AS BIGINT)");
  }
}

// CAST(x AS type) and CONVERT(x, type).
void cast(State &s, const Token &call, Range value, int typeAt, int to) {
  if (typeAt >= to || s.tokens[typeAt].kind != Word) {
    fail(s, call, "CAST needs a type: SIGNED, UNSIGNED, CHAR, DECIMAL, DOUBLE, DATE, DATETIME, TIME or BINARY");
    return;
  }
  const Token &type = s.tokens[typeAt];
  int after = typeAt + 1;
  Range size{0, 0};
  if (kind(s, after, to, Open)) {
    int c = closing(s, after, to);
    if (c < 0) return;
    size = {after, c + 1};
    after = c + 1;
  }
  if ((is(type, "SIGNED") || is(type, "UNSIGNED")) && (is(s, after, to, "INTEGER") || is(s, after, to, "INT"))) ++after;
  if (after != to) {
    fail(s, s.tokens[after], "unexpected text after the type");
    return;
  }

  const char *target = nullptr;
  bool sqliteStampCast = false, sqliteDate = false, sqliteTime = false;
  if (is(type, "SIGNED") || is(type, "UNSIGNED") || is(type, "INTEGER") || is(type, "INT"))
    target = sqlite(s) ? "INTEGER" : "BIGINT";
  else if (is(type, "CHAR") || is(type, "NCHAR"))
    target = "TEXT";
  else if (is(type, "DECIMAL"))
    target = sqlite(s) ? "REAL" : "NUMERIC";
  else if (is(type, "DOUBLE") || is(type, "REAL"))
    target = sqlite(s) ? "REAL" : "DOUBLE PRECISION";
  else if (is(type, "FLOAT"))
    target = sqlite(s) ? "REAL" : "REAL";
  else if (is(type, "BINARY"))
    target = sqlite(s) ? "BLOB" : "BYTEA";
  else if (is(type, "DATE"))
    target = sqlite(s) ? (sqliteDate = true, "") : "DATE";
  else if (is(type, "DATETIME"))
    target = sqlite(s) ? (sqliteStampCast = true, "") : "TIMESTAMP(3)";
  else if (is(type, "TIME"))
    target = sqlite(s) ? (sqliteTime = true, "") : "TIME";
  if (!target) {
    fail(s, type, "CAST cannot make this type: use SIGNED, UNSIGNED, CHAR, DECIMAL, DOUBLE, DATE, DATETIME, TIME or BINARY");
    return;
  }
  space(s);
  if (sqliteDate || sqliteTime || sqliteStampCast) {
    put(s, sqliteDate ? "date((" : sqliteTime ? "time((" : "strftime('%Y-%m-%d %H:%M:%f', (");
    range(s, value);
    put(s, "))");
    return;
  }
  if (sqlite(s) && !strcmp(target, "INTEGER")) {
    // MySQL rounds a number to the nearest whole one, as Postgres does;
    // SQLite's CAST truncates. Text still truncates, as on MySQL.
    put(s, "(CASE WHEN typeof((");
    range(s, value);
    put(s, ")) = 'real' THEN CAST(ROUND((");
    range(s, value);
    put(s, ")) AS INTEGER) ELSE CAST((");
    range(s, value);
    put(s, ") AS INTEGER) END)");
    return;
  }
  put(s, "CAST((");
  range(s, value);
  put(s, ") AS ");
  put(s, target);
  if (is(type, "DECIMAL") && size.to && !sqlite(s)) range(s, size);
  put(s, ")");
}

// CONCAT returns NULL when any part is NULL, as || does on both databases.
void concat(State &s, const Range *args, int count) {
  space(s);
  put(s, "(");
  for (int a = 0; a < count; ++a) {
    if (a) put(s, " || ");
    put(s, sqlite(s) ? "(" : "CAST((");
    range(s, args[a]);
    put(s, sqlite(s) ? ")" : ") AS TEXT)");
  }
  put(s, ")");
}

// GROUP_CONCAT([DISTINCT] x [ORDER BY ...] [SEPARATOR 's'])
void groupConcat(State &s, const Token &call, int from, int to) {
  bool distinct = is(s, from, to, "DISTINCT");
  if (distinct) ++from;
  int order = findWord(s, from, to, "ORDER");
  int separator = findWord(s, from, to, "SEPARATOR");
  int valueEnd = order >= 0 ? order : separator >= 0 ? separator : to;
  if (valueEnd == from) {
    fail(s, call, "GROUP_CONCAT needs a value");
    return;
  }
  Range parts[2];
  if (split(s, from, valueEnd, parts, 2) != 1) {
    if (!s.failed) fail(s, call, "GROUP_CONCAT takes one value; join several with CONCAT");
    return;
  }
  Range orderBy{order, separator >= 0 ? separator : to};
  const Token *sep = nullptr;
  if (separator >= 0) {
    if (separator + 2 != to || s.tokens[separator + 1].kind != String) {
      fail(s, s.tokens[separator], "SEPARATOR takes one string");
      return;
    }
    sep = &s.tokens[separator + 1];
  }
  bool comma = !sep || (sep->valueLength == 1 && s.values.data[sep->value] == ',');
  if (distinct && !comma) {
    fail(s, *sep, "GROUP_CONCAT(DISTINCT ...) can only use the ',' separator (SQLite takes no other)");
    return;
  }
  space(s);
  if (sqlite(s)) {
    put(s, distinct ? "group_concat(DISTINCT " : "group_concat(");
    range(s, parts[0]);
    if (!distinct) {
      put(s, ", ");
      if (sep) putString(s, s.values.data + sep->value, sep->valueLength);
      else put(s, "','");
    }
  } else {
    put(s, distinct ? "string_agg(DISTINCT CAST((" : "string_agg(CAST((");
    range(s, parts[0]);
    put(s, ") AS TEXT), ");
    if (sep) putString(s, s.values.data + sep->value, sep->valueLength);
    else put(s, "','");
  }
  if (order >= 0) range(s, orderBy);
  put(s, ")");
}

// EXTRACT(unit FROM x)
void extract(State &s, const Token &call, int from, int to) {
  if (to - from < 3 || !is(s.tokens[from + 1], "FROM")) {
    fail(s, call, "EXTRACT is written EXTRACT(unit FROM value)");
    return;
  }
  const Unit *unit = unitOf(s, s.tokens[from]);
  if (!unit) return;
  if (unit == &units[4]) {
    fail(s, s.tokens[from], "EXTRACT(WEEK ...) is not supported: week numbering differs between databases");
    return;
  }
  static const char *const sqliteParts[] = {"%S", "%M", "%H", "%d", nullptr, "%m", "%Y"};
  Range value{from + 2, to};
  space(s);
  if (sqlite(s)) {
    put(s, "CAST(strftime('");
    put(s, sqliteParts[unit - units]);
    put(s, "', (");
    range(s, value);
    put(s, ")) AS INTEGER)");
  } else {
    put(s, unit == &units[0] ? "CAST(floor(EXTRACT(SECOND FROM (" : "CAST(EXTRACT(");
    if (unit != &units[0]) {
      put(s, unit->word);
      put(s, " FROM (");
    }
    range(s, value);
    put(s, unit == &units[0] ? "))) AS INTEGER)" : ")) AS INTEGER)");
  }
}

int call(State &s, int i, int to) {
  const Token &t = s.tokens[i];
  int close = closing(s, i + 1, to);
  if (close < 0) return to;
  int from = i + 2;

  if (is(t, "CAST")) {
    int as = findWord(s, from, close, "AS");
    if (as < 0) {
      fail(s, t, "CAST is written CAST(value AS type)");
      return to;
    }
    cast(s, t, {from, as}, as + 1, close);
    return close + 1;
  }
  if (is(t, "CONVERT")) {
    if (findWord(s, from, close, "USING") >= 0) {
      fail(s, t, "CONVERT ... USING is not supported: all text is UTF-8");
      return to;
    }
    Range args[2];
    if (split(s, from, close, args, 2) != 2) {
      if (!s.failed) fail(s, t, "CONVERT is written CONVERT(value, type)");
      return to;
    }
    cast(s, t, args[0], args[1].from, args[1].to);
    return close + 1;
  }
  if (is(t, "GROUP_CONCAT")) {
    groupConcat(s, t, from, close);
    return close + 1;
  }
  if (is(t, "EXTRACT")) {
    extract(s, t, from, close);
    return close + 1;
  }
  if (is(t, "VALUES") && s.upsert) {  // ON DUPLICATE KEY UPDATE x = VALUES(x)
    if (close != from + 1 || !name(s, from, close)) {
      fail(s, t, "VALUES() here takes one column name");
      return to;
    }
    word(s, "excluded");
    put(s, ".");
    putName(s, s.tokens[from]);
    return close + 1;
  }

  Range args[32];
  int count = split(s, from, close, args, 32);
  if (count < 0) return to;

  if (is(t, "DATE_ADD") || is(t, "ADDDATE") || is(t, "DATE_SUB") || is(t, "SUBDATE")) {
    dateAdd(s, t, args, count, is(t, "DATE_SUB") || is(t, "SUBDATE"));
    return close + 1;
  }
  if (is(t, "TIMESTAMPDIFF")) {
    timestampDiff(s, t, args, count);
    return close + 1;
  }
  if (is(t, "CONCAT")) {
    if (!count) {
      fail(s, t, "CONCAT needs at least one value");
      return to;
    }
    concat(s, args, count);
    return close + 1;
  }
  if (clockWord(t)) {
    if (count) {
      fail(s, t, "the clock functions take no arguments here: DATETIME keeps milliseconds");
      return to;
    }
    clock(s);
    return close + 1;
  }

  bool known = false;
  for (const Function &f : functions) {
    if (!is(t, f.name)) continue;
    known = true;
    if (count < f.least || (f.most >= 0 && count > f.most)) continue;
    const char *pattern = sqlite(s) ? f.sqlite : f.postgres;
    expand(s, pattern, args, count);
    return close + 1;
  }
  char lowered[64];
  nameOf(s, t, lowered, sizeof lowered);
  if (known)
    fail(s, t, "wrong number of arguments for %s", lowered);
  else
    fail(s, t, "unknown function %s: DB SQL supports the common MySQL functions listed in Standard/DB/README.md",
         lowered);
  return to;
}

// LIMIT n, LIMIT n OFFSET m, or MySQL's LIMIT m, n.
int limit(State &s, int i, int to) {
  const Token &t = s.tokens[i];
  if (s.noLimit && !s.depth) {
    fail(s, t, "UPDATE and DELETE cannot use LIMIT: select the rows' keys in a WHERE clause");
    return to;
  }
  auto single = [&](int j) { return kind(s, j, to, Number) || kind(s, j, to, Param); };
  if (!single(i + 1)) {
    fail(s, t, "LIMIT takes a number or a ? parameter");
    return to;
  }
  word(s, "LIMIT");
  if (kind(s, i + 2, to, Comma)) {
    if (!single(i + 3)) {
      fail(s, s.tokens[i + 2], "LIMIT offset, count takes numbers or ? parameters");
      return to;
    }
    expression(s, i + 3, to);
    word(s, "OFFSET");
    expression(s, i + 1, to);
    return i + 4;
  }
  expression(s, i + 1, to);
  return i + 2;
}

// FOR UPDATE / FOR SHARE: SQLite locks the whole database for a write
// transaction instead, so it drops the clause.
int lockingClause(State &s, int i, int to) {
  int j = i + 2;
  if (is(s, j, to, "OF")) {
    ++j;
    while (name(s, j, to)) {
      ++j;
      if (!kind(s, j, to, Comma)) break;
      ++j;
    }
  }
  if (is(s, j, to, "NOWAIT")) ++j;
  else if (is(s, j, to, "SKIP") && is(s, j + 1, to, "LOCKED")) j += 2;
  if (!sqlite(s))
    for (int k = i; k < j; ++k) {
      if (s.tokens[k].kind == Comma) put(s, ",");
      else if (keyword(s.tokens[k])) putUpper(s, s.tokens[k]);
      else putName(s, s.tokens[k]);
    }
  return j;
}

int expression(State &s, int i, int to) {
  const Token &t = s.tokens[i];
  switch (t.kind) {
  case Word: {
    bool calls = kind(s, i + 1, to, Open);
    if (calls && !(keyword(t) && !is(t, "IF") && !is(t, "LEFT") && !is(t, "RIGHT") && !(is(t, "VALUES") && s.upsert)) &&
        !is(t, "REPLACE"))
      return call(s, i, to);
    if (calls && is(t, "REPLACE")) return call(s, i, to);
    if (calls && (is(t, "IF") || is(t, "LEFT") || is(t, "RIGHT"))) return call(s, i, to);

    for (const Unsupported &u : unsupported)
      if (is(t, u.word)) {
        fail(s, t, "%.*s is not supported: %s", t.length, t.at, u.hint);
        return to;
      }
    if (clockWord(t)) {
      clock(s);
      return i + 1;
    }
    if (is(t, "CURRENT_DATE") || is(t, "UTC_DATE")) {
      word(s, sqlite(s) ? "date('now')" : "CAST(NOW() AT TIME ZONE 'UTC' AS DATE)");
      return i + 1;
    }
    if (is(t, "DIV")) {
      word(s, "/");
      return i + 1;
    }
    if (is(t, "MOD")) {
      word(s, "%");
      return i + 1;
    }
    if (is(t, "REGEXP") || is(t, "RLIKE")) {
      // SQLite has no regular expressions, so neither database gets them:
      // a query runs on both or is refused on both.
      fail(s, t, "REGEXP is not supported (SQLite has no regular expressions): use LIKE");
      return to;
    }
    if (is(t, "LIMIT")) return limit(s, i, to);
    if (is(t, "ORDER") && s.noLimit && !s.depth) {
      fail(s, t, "UPDATE and DELETE cannot use ORDER BY");
      return to;
    }
    if (is(t, "FOR") && (is(s, i + 1, to, "UPDATE") || is(s, i + 1, to, "SHARE"))) return lockingClause(s, i, to);
    if (is(t, "LOCK") && is(s, i + 1, to, "IN") && is(s, i + 2, to, "SHARE") && is(s, i + 3, to, "MODE")) {
      if (!sqlite(s)) word(s, "FOR SHARE");
      return i + 4;
    }
    if (is(t, "LIKE")) {
      word(s, "LIKE");
      int end = primaryEnd(s, i + 1, to);
      range(s, i + 1, end);
      // MySQL escapes LIKE patterns with backslash, as Postgres does; SQLite
      // has no default escape character.
      if (sqlite(s) && !is(s, end, to, "ESCAPE")) word(s, "ESCAPE '\\'");
      return end;
    }
    if (s.rowAlias && kind(s, i + 1, to, Dot) && sameName(s, t, *s.rowAlias)) {
      word(s, "excluded");
      return i + 1;
    }
    if (keyword(t)) {
      putUpper(s, t);
      return i + 1;
    }
    upsertColumn(s, i, to);
    return i + 1;
  }
  case Quoted:
    if (s.rowAlias && kind(s, i + 1, to, Dot) && sameName(s, t, *s.rowAlias)) {
      word(s, "excluded");
      return i + 1;
    }
    upsertColumn(s, i, to);
    return i + 1;
  case String:
    putString(s, s.values.data + t.value, t.valueLength);
    return i + 1;
  case Hex:
    space(s);
    put(s, sqlite(s) ? "X'" : "'\\x");
    append(s.text, s.values.data + t.value, (size_t)t.valueLength);
    put(s, sqlite(s) ? "'" : "'::bytea");
    return i + 1;
  case Number:
    space(s);
    append(s.text, t.at, (size_t)t.length);
    return i + 1;
  case Param: {
    char text[16];
    snprintf(text, sizeof text, sqlite(s) ? "?%d" : "$%d", t.param - s.firstParam);
    word(s, text);
    return i + 1;
  }
  case Op:
    if (op(t, "||")) word(s, "OR");
    else if (op(t, "&&")) word(s, "AND");
    else if (op(t, "!")) word(s, "NOT");
    else if (op(t, "!=")) word(s, "<>");
    else if (op(t, "<=>")) word(s, sqlite(s) ? "IS" : "IS NOT DISTINCT FROM");
    else if (op(t, "/")) word(s, "* 1.0 /");  // MySQL divides exactly, even whole numbers
    else if (op(t, "^")) {
      fail(s, t, "bitwise XOR (^) is not supported (SQLite has none): write (a | b) & ~(a & b)");
      return to;
    } else if (op(t, ":=") || op(t, "->") || op(t, "->>")) {
      fail(s, t, "%.*s is not supported", t.length, t.at);
      return to;
    } else {
      space(s);
      append(s.text, t.at, (size_t)t.length);
    }
    return i + 1;
  case Open:
    space(s);
    put(s, "(");
    ++s.depth;
    return i + 1;
  case Close:
    put(s, ")");
    --s.depth;
    return i + 1;
  case Comma:
    put(s, ",");
    return i + 1;
  case Dot:
    put(s, ".");
    return i + 1;
  case Semi:
    return i + 1;
  }
  return i + 1;
}

// ------------------------------------------------------------- statements --

// ("a", "b") from MySQL (a, b); ASC and DESC are kept for indexes.
int nameList(State &s, int open, int to, bool order, Buffer *names) {
  if (!kind(s, open, to, Open)) {
    failAtEnd(s, open < to ? open + 1 : to, "a parenthesized list of %s is needed here", "column names");
    return to;
  }
  int close = closing(s, open, to);
  if (close < 0) return to;
  space(s);
  put(s, "(");
  int i = open + 1;
  bool first = true;
  while (i < close && !s.failed) {
    if (!name(s, i, close)) {
      fail(s, s.tokens[i], "a column name is needed here");
      return to;
    }
    if (!first) put(s, ", ");
    first = false;
    putName(s, s.tokens[i]);
    if (names) {
      char lowered[128];
      nameOf(s, s.tokens[i], lowered, sizeof lowered);
      if (names->size) append(*names, ",");
      append(*names, lowered);
    }
    ++i;
    if (kind(s, i, close, Open)) {
      fail(s, s.tokens[i], "index prefix lengths are not supported: index the whole column");
      return to;
    }
    if (order && (is(s, i, close, "ASC") || is(s, i, close, "DESC"))) putUpper(s, s.tokens[i++]);
    if (i < close) {
      if (!kind(s, i, close, Comma)) {
        fail(s, s.tokens[i], "expected a comma or ')'");
        return to;
      }
      ++i;
    }
  }
  put(s, ")");
  return close + 1;
}

// A MySQL column type.
struct Type {
  bool integer = false, boolean = false, unsignedInt = false;
};

int columnType(State &s, int i, int to, const Token &column, Type &type, bool autoIncrement) {
  if (!kind(s, i, to, Word)) {
    failAtEnd(s, i < to ? i + 1 : to, "a column type is needed after %s", "the column name");
    return to;
  }
  const Token &t = s.tokens[i++];
  Range size{0, 0};
  if (kind(s, i, to, Open)) {
    int c = closing(s, i, to);
    if (c < 0) return to;
    size = {i, c + 1};
    i = c + 1;
  }
  bool isUnsigned = false;
  while (is(s, i, to, "UNSIGNED") || is(s, i, to, "SIGNED") || is(s, i, to, "ZEROFILL")) {
    if (is(s.tokens[i], "UNSIGNED")) isUnsigned = true;
    ++i;
  }
  if (is(t, "DOUBLE") && is(s, i, to, "PRECISION")) ++i;

  const bool lite = sqlite(s);
  const char *out = nullptr;
  bool keepSize = false;
  if (is(t, "TINYINT") || is(t, "SMALLINT") || is(t, "YEAR")) {
    type.integer = true;
    out = lite ? "INTEGER" : isUnsigned ? "INTEGER" : "SMALLINT";
  } else if (is(t, "MEDIUMINT") || is(t, "INT") || is(t, "INTEGER")) {
    type.integer = true;
    out = lite ? "INTEGER" : isUnsigned ? "BIGINT" : "INTEGER";
  } else if (is(t, "BIGINT")) {
    type.integer = true;
    out = lite ? "INTEGER" : "BIGINT";
  } else if (is(t, "BOOL") || is(t, "BOOLEAN")) {
    type.boolean = true;
    out = lite ? "INTEGER" : "BOOLEAN";
  } else if (is(t, "FLOAT")) {
    out = "REAL";
  } else if (is(t, "DOUBLE") || is(t, "REAL")) {
    out = lite ? "REAL" : "DOUBLE PRECISION";
  } else if (is(t, "DECIMAL") || is(t, "NUMERIC") || is(t, "DEC") || is(t, "FIXED")) {
    out = lite ? "REAL" : "NUMERIC";
    keepSize = !lite;
  } else if (is(t, "CHAR") || is(t, "VARCHAR") || is(t, "NCHAR") || is(t, "NVARCHAR")) {
    if (!size.to) {
      fail(s, t, "%.*s needs a length, as in VARCHAR(100)", t.length, t.at);
      return to;
    }
    out = lite ? "TEXT" : is(t, "CHAR") || is(t, "NCHAR") ? "CHAR" : "VARCHAR";
    keepSize = !lite;
  } else if (is(t, "TINYTEXT") || is(t, "TEXT") || is(t, "MEDIUMTEXT") || is(t, "LONGTEXT")) {
    out = "TEXT";
  } else if (is(t, "BINARY") || is(t, "VARBINARY") || is(t, "TINYBLOB") || is(t, "BLOB") || is(t, "MEDIUMBLOB") ||
             is(t, "LONGBLOB")) {
    out = lite ? "BLOB" : "BYTEA";
  } else if (is(t, "DATE")) {
    out = lite ? "TEXT" : "DATE";
  } else if (is(t, "TIME")) {
    out = lite ? "TEXT" : "TIME(3)";
  } else if (is(t, "DATETIME") || is(t, "TIMESTAMP")) {
    out = lite ? "TEXT" : "TIMESTAMP(3)";
  } else if (is(t, "ENUM")) {
    if (!size.to) {
      fail(s, t, "ENUM needs its values, as in ENUM('a', 'b')");
      return to;
    }
    out = lite ? "TEXT" : "VARCHAR";
    int longest = 1;
    for (int j = size.from + 1; j < size.to - 1; ++j) {
      const Token &v = s.tokens[j];
      if (v.kind == Comma) continue;
      if (v.kind != String) {
        fail(s, v, "ENUM values are strings");
        return to;
      }
      if (v.valueLength > longest) longest = v.valueLength;
    }
    word(s, out);
    if (!lite) {
      char n[24];
      snprintf(n, sizeof n, "(%d)", longest);
      put(s, n);
    }
    word(s, "CHECK (");
    putName(s, column);
    word(s, "IN");
    range(s, size);
    put(s, ")");
    return i;
  } else if (is(t, "SERIAL")) {
    fail(s, t, "SERIAL is not supported: write BIGINT AUTO_INCREMENT PRIMARY KEY");
    return to;
  } else if (is(t, "JSON") || is(t, "SET") || is(t, "BIT") || is(t, "GEOMETRY") || is(t, "POINT")) {
    fail(s, t, "the %.*s type is not supported", t.length, t.at);
    return to;
  }
  if (!out) {
    fail(s, t, "unknown column type %.*s", t.length, t.at);
    return to;
  }
  if (autoIncrement && !type.integer) {
    fail(s, t, "AUTO_INCREMENT needs an integer column");
    return to;
  }
  type.unsignedInt = isUnsigned;
  word(s, autoIncrement && lite ? "INTEGER" : out);
  if (keepSize && size.to) range(s, size);
  return i;
}

// REFERENCES t (cols) [ON DELETE x] [ON UPDATE y]
int references(State &s, int i, int to) {
  word(s, "REFERENCES");
  ++i;
  if (!name(s, i, to)) {
    failAtEnd(s, i < to ? i + 1 : to, "a table name is needed after %s", "REFERENCES");
    return to;
  }
  putName(s, s.tokens[i++]);
  i = nameList(s, i, to, false, nullptr);
  while (is(s, i, to, "ON") && (is(s, i + 1, to, "DELETE") || is(s, i + 1, to, "UPDATE"))) {
    word(s, "ON");
    putUpper(s, s.tokens[i + 1]);
    i += 2;
    if (is(s, i, to, "CASCADE") || is(s, i, to, "RESTRICT")) {
      putUpper(s, s.tokens[i++]);
    } else if (is(s, i, to, "SET") && (is(s, i + 1, to, "NULL") || is(s, i + 1, to, "DEFAULT"))) {
      putUpper(s, s.tokens[i]);
      putUpper(s, s.tokens[i + 1]);
      i += 2;
    } else if (is(s, i, to, "NO") && is(s, i + 1, to, "ACTION")) {
      word(s, "NO ACTION");
      i += 2;
    } else {
      failAtEnd(s, i < to ? i + 1 : to, "expected %s", "CASCADE, RESTRICT, SET NULL, SET DEFAULT or NO ACTION");
      return to;
    }
  }
  return i;
}

// name type [modifiers]. `primaryKey` is the table's single-column primary key, if any.
void columnDefinition(State &s, Range r, const char *primaryKey, bool alter) {
  int i = r.from, to = r.to;
  const Token &column = s.tokens[i];
  bool autoIncrement = findWord(s, i, to, "AUTO_INCREMENT") >= 0;
  char lowered[128];
  nameOf(s, column, lowered, sizeof lowered);
  bool keyed = findWord(s, i, to, "PRIMARY") >= 0 || (primaryKey && strcmp(primaryKey, lowered) == 0);
  if (autoIncrement && !keyed) {
    fail(s, column, "an AUTO_INCREMENT column must be the primary key");
    return;
  }
  if (autoIncrement && alter) {
    fail(s, column, "ALTER TABLE cannot add an AUTO_INCREMENT column");
    return;
  }
  putName(s, column);
  Type type;
  i = columnType(s, i + 1, to, column, type, autoIncrement);
  if (autoIncrement) {
    // SQLite gives AUTOINCREMENT only to an INTEGER PRIMARY KEY written inline.
    word(s, sqlite(s) ? "PRIMARY KEY AUTOINCREMENT" : "GENERATED BY DEFAULT AS IDENTITY");
  }
  while (i < to && !s.failed) {
    const Token &t = s.tokens[i];
    if (is(t, "NOT") && is(s, i + 1, to, "NULL")) {
      word(s, "NOT NULL");
      i += 2;
    } else if (is(t, "NULL")) {
      word(s, "NULL");
      ++i;
    } else if (is(t, "AUTO_INCREMENT")) {
      ++i;
    } else if (is(t, "PRIMARY") && is(s, i + 1, to, "KEY")) {
      if (!(autoIncrement && sqlite(s))) word(s, "PRIMARY KEY");
      i += 2;
    } else if (is(t, "KEY")) {  // KEY alone in a column means PRIMARY KEY
      if (!(autoIncrement && sqlite(s))) word(s, "PRIMARY KEY");
      ++i;
    } else if (is(t, "UNIQUE")) {
      word(s, "UNIQUE");
      ++i;
      if (is(s, i, to, "KEY")) ++i;
    } else if (is(t, "DEFAULT")) {
      if (autoIncrement) {
        fail(s, t, "an AUTO_INCREMENT column cannot have a DEFAULT");
        return;
      }
      int end = primaryEnd(s, i + 1, to);
      if (end == i + 1) {
        failAtEnd(s, to, "a value is needed after %s", "DEFAULT");
        return;
      }
      word(s, "DEFAULT");
      const Token &v = s.tokens[i + 1];
      if (type.boolean && !sqlite(s) && v.kind == Number && end == i + 2) {
        word(s, v.length == 1 && v.at[0] == '0' ? "FALSE" : "TRUE");
      } else if (sqlite(s) && (v.kind == Word || v.kind == Open) && !is(v, "NULL") && !is(v, "TRUE") &&
                 !is(v, "FALSE")) {
        space(s);
        put(s, "(");  // SQLite takes an expression default only in parentheses
        range(s, i + 1, end);
        put(s, ")");
      } else {
        range(s, i + 1, end);
      }
      i = end;
    } else if (is(t, "COMMENT") && kind(s, i + 1, to, String)) {
      i += 2;
    } else if ((is(t, "CHARACTER") && is(s, i + 1, to, "SET")) || is(t, "CHARSET") || is(t, "COLLATE")) {
      i += is(t, "CHARACTER") ? 3 : 2;
    } else if (is(t, "ON") && is(s, i + 1, to, "UPDATE")) {
      fail(s, t, "ON UPDATE CURRENT_TIMESTAMP is not supported: set the column in the UPDATE");
      return;
    } else if (is(t, "CHECK") && kind(s, i + 1, to, Open)) {
      int end = primaryEnd(s, i + 1, to);
      word(s, "CHECK");
      range(s, i + 1, end);
      i = end;
    } else if (is(t, "REFERENCES")) {
      i = references(s, i, to);
    } else if (is(t, "GENERATED") || is(t, "AS")) {
      fail(s, t, "generated columns are not supported");
      return;
    } else {
      fail(s, t, "unexpected %.*s in this column", t.length, t.at);
      return;
    }
  }
}

// CREATE INDEX "table_name" ON "table" (cols), queued after the current statement.
void queueIndex(State &s, const char *table, const Token *indexName, bool unique, Range columns,
                const Buffer *names) {
  Buffer saved = s.text;
  s.text = s.later;
  word(s, unique ? "CREATE UNIQUE INDEX IF NOT EXISTS" : "CREATE INDEX IF NOT EXISTS");
  char full[300];
  if (indexName) {
    char lowered[128];
    nameOf(s, *indexName, lowered, sizeof lowered);
    snprintf(full, sizeof full, "%s_%s", table, lowered);
  } else {
    snprintf(full, sizeof full, "%s_%s", table, names && names->data ? names->data : "index");
    for (char *p = full; *p; ++p)
      if (*p == ',') *p = '_';
  }
  quoteName(s, full);
  word(s, "ON");
  quoteName(s, table);
  nameList(s, columns.from, columns.to, true, nullptr);
  while (s.text.size && s.text.data[s.text.size - 1] == ' ') s.text.data[--s.text.size] = 0;
  append(s.text, "", 1);
  s.later = s.text;
  s.text = saved;
  ++s.laterCount;
}

// The index or constraint name in KEY name (...), UNIQUE KEY name (...).
const Token *optionalName(State &s, int &i, int to) {
  if (name(s, i, to) && !kind(s, i, to, Open) && kind(s, i + 1, to, Open)) return &s.tokens[i++];
  return nullptr;
}

void createTable(State &s, int i, int to) {
  word(s, "CREATE TABLE");
  i += 2;
  if (is(s, i, to, "IF") && is(s, i + 1, to, "NOT") && is(s, i + 2, to, "EXISTS")) {
    word(s, "IF NOT EXISTS");
    i += 3;
  }
  if (!name(s, i, to)) {
    failAtEnd(s, i < to ? i + 1 : to, "a table name is needed after %s", "CREATE TABLE");
    return;
  }
  const Token &tableToken = s.tokens[i++];
  char table[128];
  nameOf(s, tableToken, table, sizeof table);
  putName(s, tableToken);
  if (is(s, i, to, "LIKE") || is(s, i, to, "AS") || is(s, i, to, "SELECT")) {
    fail(s, s.tokens[i], "CREATE TABLE ... %.*s is not supported: list the columns", s.tokens[i].length,
         s.tokens[i].at);
    return;
  }
  if (!kind(s, i, to, Open)) {
    failAtEnd(s, i < to ? i + 1 : to, "%s", "the column list is needed here");
    return;
  }
  int close = closing(s, i, to);
  if (close < 0) return;
  Range parts[256];
  int count = split(s, i + 1, close, parts, 256);
  if (count <= 0) {
    if (!s.failed) fail(s, s.tokens[i], "a table needs at least one column");
    return;
  }

  // The table's primary key, when it is one column given after the columns:
  // SQLite needs it inline for AUTO_INCREMENT.
  char primaryKey[128] = "";
  int primaryPart = -1;
  for (int p = 0; p < count; ++p) {
    int a = parts[p].from;
    int at = is(s, a, parts[p].to, "CONSTRAINT") ? a + (name(s, a + 1, parts[p].to) && !is(s, a + 1, parts[p].to, "PRIMARY") ? 2 : 1) : a;
    if (is(s, at, parts[p].to, "PRIMARY") && kind(s, at + 2, parts[p].to, Open) && at + 5 == parts[p].to &&
        name(s, at + 3, parts[p].to)) {
      nameOf(s, s.tokens[at + 3], primaryKey, sizeof primaryKey);
      primaryPart = p;
    }
  }
  bool autoKey = false;
  for (int p = 0; p < count; ++p)
    if (findWord(s, parts[p].from, parts[p].to, "AUTO_INCREMENT") >= 0) autoKey = true;

  space(s);
  put(s, "(");
  bool first = true;
  for (int p = 0; p < count && !s.failed; ++p) {
    int a = parts[p].from, end = parts[p].to;
    const Token &t = s.tokens[a];
    if (is(t, "CONSTRAINT")) {  // names of keys and checks are dropped; unique ones become table_name
      ++a;
      if (name(s, a, end) && !is(s, a, end, "PRIMARY") && !is(s, a, end, "UNIQUE") && !is(s, a, end, "FOREIGN") &&
          !is(s, a, end, "CHECK"))
        ++a;
    }
    const Token &head = s.tokens[a];
    if (is(head, "PRIMARY") && is(s, a + 1, end, "KEY")) {
      if (p == primaryPart && autoKey && sqlite(s)) continue;  // written inline with the column
      if (!first) put(s, ",");
      first = false;
      word(s, "PRIMARY KEY");
      nameList(s, a + 2, end, false, nullptr);
    } else if (is(head, "UNIQUE")) {
      ++a;
      if (is(s, a, end, "KEY") || is(s, a, end, "INDEX")) ++a;
      const Token *indexName = optionalName(s, a, end);
      if (!first) put(s, ",");
      first = false;
      if (indexName) {
        char lowered[128], full[300];
        nameOf(s, *indexName, lowered, sizeof lowered);
        snprintf(full, sizeof full, "%s_%s", table, lowered);
        word(s, "CONSTRAINT");
        quoteName(s, full);
      }
      word(s, "UNIQUE");
      nameList(s, a, end, false, nullptr);
    } else if (is(head, "KEY") || is(head, "INDEX")) {
      ++a;
      const Token *indexName = optionalName(s, a, end);
      Buffer names;
      Buffer saved = s.text;  // only to collect the names
      s.text = Buffer{};
      nameList(s, a, end, true, &names);
      free(s.text.data);
      s.text = saved;
      queueIndex(s, table, indexName, false, {a, end}, &names);
      free(names.data);
    } else if (is(head, "FOREIGN") && is(s, a + 1, end, "KEY")) {
      a += 2;
      optionalName(s, a, end);
      if (!first) put(s, ",");
      first = false;
      word(s, "FOREIGN KEY");
      a = nameList(s, a, end, false, nullptr);
      if (!is(s, a, end, "REFERENCES")) {
        failAtEnd(s, a < end ? a + 1 : end, "%s", "REFERENCES is needed here");
        return;
      }
      a = references(s, a, end);
      if (a < end) fail(s, s.tokens[a], "unexpected text after the foreign key");
    } else if (is(head, "CHECK")) {
      if (!first) put(s, ",");
      first = false;
      range(s, a, end);
    } else if (is(head, "FULLTEXT") || is(head, "SPATIAL")) {
      fail(s, head, "%.*s indexes are not supported", head.length, head.at);
    } else if (name(s, a, end)) {
      if (!first) put(s, ",");
      first = false;
      columnDefinition(s, {a, end}, primaryKey[0] ? primaryKey : nullptr, false);
    } else {
      fail(s, head, "expected a column or a key");
    }
  }
  put(s, ")");
  // Table options (ENGINE=, DEFAULT CHARSET=, COLLATE=, AUTO_INCREMENT=, COMMENT=) mean nothing elsewhere.
  for (int j = close + 1; j < to; ++j) {
    const Token &o = s.tokens[j];
    if (o.kind != Word && o.kind != Op && o.kind != String && o.kind != Number && o.kind != Comma) {
      fail(s, o, "unexpected text after the table");
      return;
    }
  }
  if (sqlite(s)) word(s, "STRICT");
}

void createIndex(State &s, int i, int to) {
  bool unique = is(s, i + 1, to, "UNIQUE");
  i += unique ? 3 : 2;
  bool ifNotExists = is(s, i, to, "IF") && is(s, i + 1, to, "NOT") && is(s, i + 2, to, "EXISTS");
  if (ifNotExists) i += 3;
  if (!name(s, i, to) || !is(s, i + 1, to, "ON") || !name(s, i + 2, to)) {
    fail(s, s.tokens[i < to ? i : to - 1], "CREATE INDEX is written CREATE INDEX name ON table (columns)");
    return;
  }
  char table[128], index[128], full[300];
  nameOf(s, s.tokens[i + 2], table, sizeof table);
  nameOf(s, s.tokens[i], index, sizeof index);
  snprintf(full, sizeof full, "%s_%s", table, index);
  word(s, unique ? "CREATE UNIQUE INDEX" : "CREATE INDEX");
  if (ifNotExists) word(s, "IF NOT EXISTS");
  quoteName(s, full);
  word(s, "ON");
  putName(s, s.tokens[i + 2]);
  int end = nameList(s, i + 3, to, true, nullptr);
  if (end < to && !s.failed) fail(s, s.tokens[end], "unexpected text after the index");
}

// DROP INDEX name ON table
void dropIndex(State &s, int i, int to) {
  i += 2;
  bool ifExists = is(s, i, to, "IF") && is(s, i + 1, to, "EXISTS");
  if (ifExists) i += 2;
  if (!name(s, i, to) || !is(s, i + 1, to, "ON") || !name(s, i + 2, to) || i + 3 != to) {
    fail(s, s.tokens[i < to ? i : to - 1], "DROP INDEX is written DROP INDEX name ON table");
    return;
  }
  char table[128], index[128], full[300];
  nameOf(s, s.tokens[i + 2], table, sizeof table);
  nameOf(s, s.tokens[i], index, sizeof index);
  snprintf(full, sizeof full, "%s_%s", table, index);
  word(s, ifExists ? "DROP INDEX IF EXISTS" : "DROP INDEX");
  quoteName(s, full);
}

// ALTER TABLE t action, action ...: one statement per action, since SQLite
// takes one at a time.
void alterTable(State &s, int i, int to) {
  i += 2;
  if (!name(s, i, to)) {
    failAtEnd(s, i < to ? i + 1 : to, "a table name is needed after %s", "ALTER TABLE");
    return;
  }
  const Token &tableToken = s.tokens[i++];
  char table[128];
  nameOf(s, tableToken, table, sizeof table);
  Range actions[64];
  int count = split(s, i, to, actions, 64);
  if (count <= 0) {
    if (!s.failed) failAtEnd(s, to, "%s", "an action is needed after the table name");
    return;
  }
  for (int a = 0; a < count && !s.failed; ++a) {
    int j = actions[a].from, end = actions[a].to;
    if (a) finishStatement(s);
    const Token &t = s.tokens[j];
    auto begin = [&] {
      word(s, "ALTER TABLE");
      putName(s, tableToken);
    };
    if (is(t, "ADD") && (is(s, j + 1, end, "INDEX") || is(s, j + 1, end, "KEY") || is(s, j + 1, end, "UNIQUE"))) {
      bool unique = is(s, j + 1, end, "UNIQUE");
      j += 2;
      if (unique && (is(s, j, end, "INDEX") || is(s, j, end, "KEY"))) ++j;
      const Token *indexName = optionalName(s, j, end);
      Buffer names;
      Buffer saved = s.text;
      s.text = Buffer{};
      nameList(s, j, end, true, &names);
      free(s.text.data);
      s.text = saved;
      // The index statement takes this statement's place.
      Buffer savedLater = s.later;
      int savedCount = s.laterCount;
      s.later = Buffer{};
      s.laterCount = 0;
      queueIndex(s, table, indexName, unique, {j, end}, &names);
      if (s.later.size) append(s.text, s.later.data, s.later.size - 1);
      free(s.later.data);
      s.later = savedLater;
      s.laterCount = savedCount;
      free(names.data);
    } else if (is(t, "ADD")) {
      ++j;
      if (is(s, j, end, "COLUMN")) ++j;
      if (is(s, j, end, "PRIMARY") || is(s, j, end, "CONSTRAINT") || is(s, j, end, "FOREIGN")) {
        fail(s, s.tokens[j], "ALTER TABLE cannot add keys or constraints: declare them in CREATE TABLE");
        return;
      }
      int f = findWord(s, j, end, "FIRST"), af = findWord(s, j, end, "AFTER");
      if (f >= 0 || af >= 0) {
        fail(s, s.tokens[f >= 0 ? f : af], "FIRST and AFTER are not supported: new columns go last");
        return;
      }
      begin();
      word(s, "ADD COLUMN");
      columnDefinition(s, {j, end}, nullptr, true);
    } else if (is(t, "DROP") && (is(s, j + 1, end, "INDEX") || is(s, j + 1, end, "KEY"))) {
      if (!name(s, j + 2, end) || j + 3 != end) {
        fail(s, t, "DROP INDEX takes the index name");
        return;
      }
      char index[128], full[300];
      nameOf(s, s.tokens[j + 2], index, sizeof index);
      snprintf(full, sizeof full, "%s_%s", table, index);
      word(s, "DROP INDEX");
      quoteName(s, full);
    } else if (is(t, "DROP")) {
      ++j;
      if (is(s, j, end, "COLUMN")) ++j;
      if (!name(s, j, end) || j + 1 != end || is(s, j, end, "PRIMARY") || is(s, j, end, "FOREIGN")) {
        fail(s, t, "ALTER TABLE ... DROP takes a column or an INDEX");
        return;
      }
      begin();
      word(s, "DROP COLUMN");
      putName(s, s.tokens[j]);
    } else if (is(t, "RENAME") && is(s, j + 1, end, "COLUMN")) {
      if (!name(s, j + 2, end) || !is(s, j + 3, end, "TO") || !name(s, j + 4, end) || j + 5 != end) {
        fail(s, t, "RENAME COLUMN is written RENAME COLUMN old TO new");
        return;
      }
      begin();
      word(s, "RENAME COLUMN");
      putName(s, s.tokens[j + 2]);
      word(s, "TO");
      putName(s, s.tokens[j + 4]);
    } else if (is(t, "RENAME") && (is(s, j + 1, end, "TO") || is(s, j + 1, end, "AS") || name(s, j + 1, end))) {
      ++j;
      if (is(s, j, end, "TO") || is(s, j, end, "AS")) ++j;
      if (!name(s, j, end) || j + 1 != end) {
        fail(s, t, "RENAME is written RENAME TO new_name");
        return;
      }
      begin();
      word(s, "RENAME TO");
      putName(s, s.tokens[j]);
    } else if (is(t, "MODIFY") || is(t, "CHANGE") || is(t, "ALTER")) {
      fail(s, t, "changing a column is not supported (SQLite cannot): add a new column and copy the data");
      return;
    } else {
      fail(s, t, "unknown ALTER TABLE action");
      return;
    }
  }
}

// Picks the unique key an upsert conflicts on: ON CONFLICT names one.
bool conflictKey(State &s, const Token &at, const char *table, const char *inserted, char *key, size_t size) {
  if (!s.keys) {
    // No connection, as in duckc's compile-time check: the schema is unknown,
    // so the key is checked when the statement runs.
    snprintf(key, size, "%s", inserted);
    return true;
  }
  char keys[2048];
  keys[0] = 0;
  if (!s.keys(s.context, table, keys, sizeof keys)) {
    fail(s, at, "table %s does not exist", table);
    return false;
  }
  // Every key whose columns are all inserted could conflict; MySQL checks
  // them all, ON CONFLICT only one, so exactly one must qualify.
  int found = 0;
  char *k = keys;
  while (*k) {
    char *end = strchr(k, ';');
    size_t length = end ? (size_t)(end - k) : strlen(k);
    bool all = true;
    for (size_t c = 0; c < length && all;) {
      size_t e = c;
      while (e < length && k[e] != ',') ++e;
      bool inList = false;
      for (const char *p = inserted; *p;) {
        const char *q = strchr(p, ',');
        size_t n = q ? (size_t)(q - p) : strlen(p);
        if (n == e - c && memcmp(p, k + c, n) == 0) inList = true;
        p = q ? q + 1 : p + n;
      }
      all = inList;
      c = e + 1;
    }
    if (all) {
      if (++found == 1) snprintf(key, size, "%.*s", (int)length, k);
    }
    k = end ? end + 1 : k + length;
  }
  if (found == 1) return true;
  fail(s, at,
       found ? "the inserted columns match several unique keys of %s, and only one can be checked: insert fewer key columns"
             : "the inserted columns hold no unique key of %s, so no row can conflict",
       table);
  return false;
}

// Where ON DUPLICATE KEY UPDATE starts, outside parentheses; -1 when it is not there.
int duplicate(State &s, int i, int to) {
  for (int j = i, depth = 0; j < to; ++j) {
    if (s.tokens[j].kind == Open) ++depth;
    if (s.tokens[j].kind == Close) --depth;
    if (!depth && is(s.tokens[j], "ON") && is(s, j + 1, to, "DUPLICATE")) return j;
  }
  return -1;
}

void insert(State &s, int i, int to) {
  const Token &head = s.tokens[i];
  bool replace = is(head, "REPLACE");
  ++i;
  bool ignore = is(s, i, to, "IGNORE");
  if (ignore) {
    if (replace) {
      fail(s, s.tokens[i], "REPLACE cannot be IGNORE");
      return;
    }
    ++i;
  }
  if (is(s, i, to, "INTO")) ++i;
  if (!name(s, i, to)) {
    failAtEnd(s, i < to ? i + 1 : to, "a table name is needed after %s", "INSERT INTO");
    return;
  }
  const Token &tableToken = s.tokens[i++];
  char table[128];
  nameOf(s, tableToken, table, sizeof table);
  if (is(s, i, to, "SET")) {
    fail(s, s.tokens[i], "INSERT ... SET is not supported: write INSERT INTO t (columns) VALUES (...)");
    return;
  }

  // Both databases get INSERT ... ON CONFLICT, so IGNORE, REPLACE and ON
  // DUPLICATE KEY UPDATE skip or update the same rows everywhere: SQLite's
  // own INSERT OR IGNORE would also skip NOT NULL and CHECK failures, and its
  // REPLACE would delete the old row, resetting the columns not inserted.
  const bool lite = sqlite(s);
  const bool conflict = ignore || replace || duplicate(s, i, to) >= 0;
  word(s, "INSERT INTO");
  putName(s, tableToken);
  Buffer columns;
  if (kind(s, i, to, Open)) i = nameList(s, i, to, false, &columns);
  if (s.failed) {
    free(columns.data);
    return;
  }

  const int duplicate = ::duplicate(s, i, to);
  int sourceEnd = duplicate >= 0 ? duplicate : to;
  bool values = is(s, i, to, "VALUES") || is(s, i, to, "VALUE");
  const Token *alias = nullptr;
  if (values && sourceEnd - 2 > i && is(s.tokens[sourceEnd - 2], "AS") && name(s, sourceEnd - 1, to) &&
      s.tokens[sourceEnd - 3].kind == Close) {
    alias = &s.tokens[sourceEnd - 1];
    sourceEnd -= 2;
  }
  if (values) {
    word(s, "VALUES");
    range(s, i + 1, sourceEnd);
  } else if (is(s, i, to, "SELECT") || is(s, i, to, "WITH") || kind(s, i, to, Open)) {
    // SQLite reads ON CONFLICT after a SELECT's own clauses as a join
    // constraint unless the SELECT ends in a WHERE.
    if (conflict && lite) word(s, "SELECT * FROM (");
    range(s, i, sourceEnd);
    if (conflict && lite) word(s, ") WHERE true");
  } else {
    failAtEnd(s, i < to ? i + 1 : to, "%s", "VALUES or SELECT is needed here");
    free(columns.data);
    return;
  }

  if ((duplicate >= 0 || replace) && !columns.size) {
    fail(s, head, "name the inserted columns: they say which unique key the row can conflict on");
    free(columns.data);
    return;
  }
  if (ignore) word(s, "ON CONFLICT DO NOTHING");

  if (duplicate >= 0) {
    if (!is(s, duplicate + 2, to, "KEY") || !is(s, duplicate + 3, to, "UPDATE")) {
      fail(s, s.tokens[duplicate], "this is written ON DUPLICATE KEY UPDATE");
      free(columns.data);
      return;
    }
    char key[512];
    if (!conflictKey(s, s.tokens[duplicate], table, columns.data, key, sizeof key)) {
      free(columns.data);
      return;
    }
    word(s, "ON CONFLICT (");
    bool first = true;
    for (char *p = key; *p;) {
      char *comma = strchr(p, ',');
      if (comma) *comma = 0;
      if (!first) put(s, ", ");
      first = false;
      quoteName(s, p);
      p = comma ? comma + 1 : p + strlen(p);
    }
    put(s, ") DO UPDATE SET");
    s.upsert = true;
    s.rowAlias = alias;
    s.upsertTable = &tableToken;
    s.upsertStart = duplicate + 4;
    range(s, duplicate + 4, to);
    s.upsert = false;
    s.rowAlias = nullptr;
    s.upsertTable = nullptr;
  } else if (replace) {
    // REPLACE: every inserted column that is not part of the key takes the new value.
    char key[512];
    if (!conflictKey(s, head, table, columns.data, key, sizeof key)) {
      free(columns.data);
      return;
    }
    word(s, "ON CONFLICT (");
    bool first = true;
    char keyList[512];
    snprintf(keyList, sizeof keyList, "%s", key);
    for (char *p = keyList; *p;) {
      char *comma = strchr(p, ',');
      if (comma) *comma = 0;
      if (!first) put(s, ", ");
      first = false;
      quoteName(s, p);
      p = comma ? comma + 1 : p + strlen(p);
    }
    put(s, ")");
    bool any = false;
    for (const char *p = columns.data; *p;) {
      const char *comma = strchr(p, ',');
      size_t n = comma ? (size_t)(comma - p) : strlen(p);
      char column[128];
      snprintf(column, sizeof column, "%.*s", (int)n, p);
      bool inKey = false;
      for (const char *k = key; *k;) {
        const char *kc = strchr(k, ',');
        size_t kn = kc ? (size_t)(kc - k) : strlen(k);
        if (kn == n && memcmp(k, p, n) == 0) inKey = true;
        k = kc ? kc + 1 : k + kn;
      }
      if (!inKey) {
        word(s, any ? "," : "DO UPDATE SET");
        any = true;
        quoteName(s, column);
        word(s, "= excluded.");
        s.text.data[--s.text.size] = 0;  // no space after the dot
        put(s, ".");
        quoteName(s, column);
      }
      p = comma ? comma + 1 : p + n;
    }
    if (!any) word(s, "DO NOTHING");
  }
  free(columns.data);
}

void update(State &s, int i, int to) {
  word(s, "UPDATE");
  ++i;
  if (is(s, i, to, "IGNORE") || is(s, i, to, "LOW_PRIORITY")) {
    fail(s, s.tokens[i], "UPDATE %.*s is not supported", s.tokens[i].length, s.tokens[i].at);
    return;
  }
  if (!name(s, i, to)) {
    failAtEnd(s, i < to ? i + 1 : to, "a table name is needed after %s", "UPDATE");
    return;
  }
  putName(s, s.tokens[i++]);
  if (is(s, i, to, "AS")) {
    word(s, "AS");
    ++i;
  }
  if (name(s, i, to) && !is(s, i, to, "SET")) putName(s, s.tokens[i++]);
  if (!is(s, i, to, "SET")) {
    fail(s, s.tokens[i < to ? i : to - 1], "UPDATE takes one table: multi-table UPDATE and JOIN are not supported");
    return;
  }
  s.noLimit = true;
  range(s, i, to);
  s.noLimit = false;
}

void remove(State &s, int i, int to) {
  if (!is(s, i + 1, to, "FROM")) {
    fail(s, s.tokens[i], "DELETE is written DELETE FROM table: multi-table DELETE is not supported");
    return;
  }
  word(s, "DELETE FROM");
  i += 2;
  if (!name(s, i, to)) {
    failAtEnd(s, i < to ? i + 1 : to, "a table name is needed after %s", "DELETE FROM");
    return;
  }
  putName(s, s.tokens[i++]);
  if (is(s, i, to, "AS")) {
    word(s, "AS");
    ++i;
  }
  if (name(s, i, to) && !is(s, i, to, "WHERE") && !is(s, i, to, "ORDER") && !is(s, i, to, "LIMIT")) {
    if (is(s, i, to, "USING") || kind(s, i, to, Comma)) {
      fail(s, s.tokens[i], "DELETE takes one table: USING and JOIN are not supported");
      return;
    }
    putName(s, s.tokens[i++]);
  }
  s.noLimit = true;
  range(s, i, to);
  s.noLimit = false;
}

// DROP TABLE [IF EXISTS] a, b: one statement a table, since SQLite takes one.
void dropTable(State &s, int i, int to) {
  int j = i + 2;
  bool exists = is(s, j, to, "IF") && is(s, j + 1, to, "EXISTS");
  if (exists) j += 2;
  int end = to;
  if (end > j && (is(s.tokens[end - 1], "CASCADE") || is(s.tokens[end - 1], "RESTRICT"))) {
    fail(s, s.tokens[end - 1], "DROP TABLE takes no CASCADE or RESTRICT: drop the tables that refer to it first");
    return;
  }
  bool first = true;
  while (j < end && !s.failed) {
    if (!name(s, j, end) || (j + 1 < end && !kind(s, j + 1, end, Comma))) {
      fail(s, s.tokens[j], "DROP TABLE takes table names separated by commas");
      return;
    }
    if (!first) finishStatement(s);
    first = false;
    word(s, exists ? "DROP TABLE IF EXISTS" : "DROP TABLE");
    putName(s, s.tokens[j]);
    j += 2;
  }
  if (first) fail(s, s.tokens[i + 1], "DROP TABLE needs a table name");
}

void statement(State &s, int i, int to) {
  s.depth = 0;
  const Token &t = s.tokens[i];
  if (is(t, "SELECT") || is(t, "WITH") || t.kind == Open) {
    range(s, i, to);
  } else if (is(t, "INSERT") || is(t, "REPLACE")) {
    insert(s, i, to);
  } else if (is(t, "UPDATE")) {
    update(s, i, to);
  } else if (is(t, "DELETE")) {
    remove(s, i, to);
  } else if (is(t, "CREATE")) {
    int j = i + 1;
    if (is(s, j, to, "TEMPORARY")) {
      fail(s, s.tokens[j], "temporary tables are not supported");
    } else if (is(s, j, to, "TABLE")) {
      createTable(s, i, to);
    } else if (is(s, j, to, "INDEX") || (is(s, j, to, "UNIQUE") && is(s, j + 1, to, "INDEX"))) {
      createIndex(s, i, to);
    } else if (is(s, j, to, "VIEW")) {
      range(s, i, to);
    } else {
      fail(s, t, "CREATE makes a TABLE, INDEX or VIEW here");
    }
  } else if (is(t, "DROP")) {
    if (is(s, i + 1, to, "INDEX"))
      dropIndex(s, i, to);
    else if (is(s, i + 1, to, "TABLE"))
      dropTable(s, i, to);
    else if (is(s, i + 1, to, "VIEW"))
      range(s, i, to);
    else
      fail(s, t, "DROP removes a TABLE, INDEX or VIEW here");
  } else if (is(t, "ALTER")) {
    if (!is(s, i + 1, to, "TABLE"))
      fail(s, t, "ALTER changes a TABLE here");
    else
      alterTable(s, i, to);
  } else if (is(t, "TRUNCATE")) {
    int j = i + 1;
    if (is(s, j, to, "TABLE")) ++j;
    if (!name(s, j, to) || j + 1 != to) {
      fail(s, t, "TRUNCATE takes one table");
      return;
    }
    word(s, sqlite(s) ? "DELETE FROM" : "TRUNCATE TABLE");
    putName(s, s.tokens[j]);
  } else if (is(t, "START") && is(s, i + 1, to, "TRANSACTION") && i + 2 == to) {
    word(s, "BEGIN");
  } else if ((is(t, "BEGIN") || is(t, "COMMIT") || is(t, "ROLLBACK")) && (i + 1 == to || is(s, i + 1, to, "WORK"))) {
    putUpper(s, t);
  } else if (is(t, "SAVEPOINT") || is(t, "RELEASE") || is(t, "ROLLBACK")) {
    range(s, i, to);
  } else {
    fail(s, t, "%.*s statements are not supported", t.length, t.at);
  }
}

}  // namespace

extern "C" int duck_sql_translate(const char *sql, size_t length, int target, DuckSqlUniqueKeys keys, void *context,
                                  DuckSqlOutput *out) {
  if (!out) return 0;
  memset(out, 0, sizeof *out);
  if (!sql || (target != DUCK_SQL_SQLITE && target != DUCK_SQL_POSTGRES)) {
    snprintf(out->error, sizeof out->error, "no SQL, or an unknown database");
    return 0;
  }
  State s;
  s.sql = sql;
  s.length = length;
  s.target = target;
  s.keys = keys;
  s.context = context;
  s.out = out;

  if (tokenize(s)) {
    int start = 0, seen = 0;
    for (int i = 0; i <= s.count && !s.failed; ++i) {
      if (i < s.count && s.tokens[i].kind != Semi) {
        if (s.tokens[i].kind == Param) ++seen;
        continue;
      }
      if (i > start) {
        s.paramCount = seen - s.firstParam;
        statement(s, start, i);
        if (!s.failed) finishStatement(s);
      }
      start = i + 1;
      s.firstParam = seen;
    }
    if (!s.failed && !s.statements) fail(s, 1, 1, "there is no statement here");
  }
  if (!s.failed && (s.text.broken || s.later.broken || s.ranges.broken)) fail(s, 1, 1, "out of memory");
  free(s.tokens);
  free(s.values.data);
  free(s.later.data);
  if (s.failed) {
    free(s.text.data);
    free(s.ranges.data);
    return 0;
  }
  // first and count share one block, which ranges holds pairwise.
  int *pairs = (int *)s.ranges.data;
  int *block = (int *)malloc(sizeof(int) * 2 * (size_t)s.statements);
  if (!block) {
    free(s.text.data);
    free(pairs);
    memset(out, 0, sizeof *out);
    snprintf(out->error, sizeof out->error, "out of memory");
    out->line = out->column = 1;
    return 0;
  }
  for (int k = 0; k < s.statements; ++k) {
    block[k] = pairs[2 * k];
    block[s.statements + k] = pairs[2 * k + 1];
  }
  free(pairs);
  out->first = block;
  out->count = block + s.statements;
  out->text = s.text.data;
  out->size = s.text.size;
  out->statements = s.statements;
  return 1;
}

extern "C" void duck_sql_release(DuckSqlOutput *out) {
  if (!out) return;
  free(out->text);
  free(out->first);
  out->text = nullptr;
  out->first = out->count = nullptr;
  out->size = 0;
}
