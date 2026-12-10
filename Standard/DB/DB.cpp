// Native side of Duck's DB namespace: one C ABI over every database driver.
//
// DB.Open picks the driver from the connection string:
//   sqlite:path          SQLite, built in (vendor/sqlite); sqlite::memory: for
//                        a private in-memory database
//   postgres://...       Postgres through libpq, loaded when first needed
//   postgresql://...     (libpq.dll on Windows, libpq.so.5 on Linux; the
//                        DUCK_LIBPQ environment variable names another file)
//
// Every statement is MySQL syntax, translated by Sql.cpp for the driver.
// Translations are cached per connection, and SQLite keeps their prepared
// statements, so a query string used again costs neither a parse nor a
// catalog lookup.
//
// Like the other standard runtimes this needs only the C library: no C++
// runtime, exceptions or RTTI. A connection serializes its calls with a lock,
// so tasks may share one; a cursor belongs to whoever ran the query.
#include "Sql.h"
#include "sqlite3.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#include <pthread.h>
#endif

namespace {

// ---------------------------------------------------------------- errors --

// The same numbers as Duck's DbError.
enum Error { None = 0, Retry, Duplicate, ForeignKey, NotNull, Check, Connection, Syntax, Other };

struct Problem {
  int error = None;
  char code[16] = "";    // SQLite's extended result code or Postgres's SQLSTATE
  char message[400] = "";
  int line = 0, column = 0;  // translation errors: where in the statement
};

void clear(Problem &p) {
  p.error = None;
  p.code[0] = 0;
  p.message[0] = 0;
  p.line = p.column = 0;
}

void report(Problem &p, int error, const char *code, const char *format, ...) {
  p.error = error;
  snprintf(p.code, sizeof p.code, "%s", code ? code : "");
  va_list list;
  va_start(list, format);
  vsnprintf(p.message, sizeof p.message, format, list);
  va_end(list);
  // Drivers end their messages with a newline; Duck's do not.
  size_t n = strlen(p.message);
  while (n && (p.message[n - 1] == '\n' || p.message[n - 1] == ' ')) p.message[--n] = 0;
  p.line = p.column = 0;
}

int sqliteError(int code) {
  switch (code) {
  case SQLITE_BUSY:
  case SQLITE_LOCKED:
  case SQLITE_BUSY_SNAPSHOT:
  case SQLITE_BUSY_RECOVERY:
  case SQLITE_LOCKED_SHAREDCACHE:
    return Retry;
  case SQLITE_CONSTRAINT_UNIQUE:
  case SQLITE_CONSTRAINT_PRIMARYKEY:
  case SQLITE_CONSTRAINT_ROWID:
    return Duplicate;
  case SQLITE_CONSTRAINT_FOREIGNKEY:
    return ForeignKey;
  case SQLITE_CONSTRAINT_NOTNULL:
    return NotNull;
  case SQLITE_CONSTRAINT_CHECK:
    return Check;
  default:
    break;
  }
  switch (code & 0xFF) {
  case SQLITE_BUSY:
  case SQLITE_LOCKED:
    return Retry;
  case SQLITE_CANTOPEN:
  case SQLITE_NOTADB:
  case SQLITE_IOERR:
  case SQLITE_CORRUPT:
  case SQLITE_FULL:
  case SQLITE_READONLY:
  case SQLITE_PERM:
    return Connection;
  case SQLITE_ERROR:
    return Syntax;  // no such table or column, and the like
  default:
    return Other;
  }
}

int postgresError(const char *state) {
  if (!state || strlen(state) != 5) return Other;
  if (!strcmp(state, "40001") || !strcmp(state, "40P01") || !strcmp(state, "55P03")) return Retry;
  if (!strcmp(state, "23505")) return Duplicate;
  if (!strcmp(state, "23503")) return ForeignKey;
  if (!strcmp(state, "23502")) return NotNull;
  if (!strcmp(state, "23514")) return Check;
  if (!strncmp(state, "08", 2) || !strncmp(state, "57P", 3) || !strncmp(state, "53", 2)) return Connection;
  if (!strncmp(state, "42", 2)) return Syntax;
  return Other;
}

// ------------------------------------------------------------------ lock --

struct Lock {
#ifdef _WIN32
  SRWLOCK lock = SRWLOCK_INIT;
  void init() { InitializeSRWLock(&lock); }
  void destroy() {}
  void enter() { AcquireSRWLockExclusive(&lock); }
  void leave() { ReleaseSRWLockExclusive(&lock); }
#else
  pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  void init() { pthread_mutex_init(&lock, nullptr); }
  void destroy() { pthread_mutex_destroy(&lock); }
  void enter() { pthread_mutex_lock(&lock); }
  void leave() { pthread_mutex_unlock(&lock); }
#endif
};

struct Held {
  Lock &lock;
  explicit Held(Lock &l) : lock(l) { lock.enter(); }
  ~Held() { lock.leave(); }
};

// ----------------------------------------------------------------- libpq --

typedef struct pg_conn PGconn;
typedef struct pg_result PGresult;
typedef unsigned int Oid;

enum { CONNECTION_OK = 0 };
enum { PGRES_EMPTY_QUERY = 0, PGRES_COMMAND_OK = 1, PGRES_TUPLES_OK = 2 };
enum { PG_DIAG_SQLSTATE = 'C' };

struct LibPq {
  bool loaded = false, tried = false;
  char problem[200] = "";
  PGconn *(*connectdb)(const char *);
  int (*status)(const PGconn *);
  char *(*errorMessage)(const PGconn *);
  void (*finish)(PGconn *);
  int (*setClientEncoding)(PGconn *, const char *);
  PGresult *(*exec)(PGconn *, const char *);
  PGresult *(*execParams)(PGconn *, const char *, int, const Oid *, const char *const *, const int *, const int *, int);
  int (*resultStatus)(const PGresult *);
  char *(*resultErrorField)(const PGresult *, int);
  char *(*resultErrorMessage)(const PGresult *);
  void (*clear)(PGresult *);
  int (*ntuples)(const PGresult *);
  int (*nfields)(const PGresult *);
  char *(*getvalue)(const PGresult *, int, int);
  int (*getlength)(const PGresult *, int, int);
  int (*getisnull)(const PGresult *, int, int);
  Oid (*ftype)(const PGresult *, int);
  char *(*cmdTuples)(PGresult *);
};

LibPq pq;
Lock pqLock;

// Postgres type OIDs the cursor reads specially.
enum : Oid { BoolOid = 16, ByteaOid = 17, Int8Oid = 20, TextOid = 25, Float8Oid = 701, TimestampOid = 1114 };

bool loadLibPq() {
  Held held(pqLock);
  if (pq.tried) return pq.loaded;
  pq.tried = true;
  const char *custom = getenv("DUCK_LIBPQ");
#ifdef _WIN32
  HMODULE library = nullptr;
  if (custom && *custom) {
    wchar_t wide[1024];
    if (MultiByteToWideChar(CP_UTF8, 0, custom, -1, wide, 1024)) library = LoadLibraryW(wide);
  } else {
    library = LoadLibraryW(L"libpq.dll");
  }
  auto find = [&](const char *name) { return (void *)GetProcAddress(library, name); };
  const char *tried = custom && *custom ? custom : "libpq.dll";
#else
  void *library = nullptr;
  if (custom && *custom) {
    library = dlopen(custom, RTLD_NOW | RTLD_LOCAL);
  } else {
    library = dlopen("libpq.so.5", RTLD_NOW | RTLD_LOCAL);
    if (!library) library = dlopen("libpq.so", RTLD_NOW | RTLD_LOCAL);
  }
  auto find = [&](const char *name) { return dlsym(library, name); };
  const char *tried = custom && *custom ? custom : "libpq.so.5";
#endif
  if (!library) {
    snprintf(pq.problem, sizeof pq.problem,
             "Postgres needs libpq, and %s could not be loaded: install the Postgres client library", tried);
    return false;
  }
  bool all = true;
  auto bind = [&](auto &slot, const char *name) {
    void *f = find(name);
    if (!f) all = false;
    memcpy(&slot, &f, sizeof f);
  };
  bind(pq.connectdb, "PQconnectdb");
  bind(pq.status, "PQstatus");
  bind(pq.errorMessage, "PQerrorMessage");
  bind(pq.finish, "PQfinish");
  bind(pq.setClientEncoding, "PQsetClientEncoding");
  bind(pq.exec, "PQexec");
  bind(pq.execParams, "PQexecParams");
  bind(pq.resultStatus, "PQresultStatus");
  bind(pq.resultErrorField, "PQresultErrorField");
  bind(pq.resultErrorMessage, "PQresultErrorMessage");
  bind(pq.clear, "PQclear");
  bind(pq.ntuples, "PQntuples");
  bind(pq.nfields, "PQnfields");
  bind(pq.getvalue, "PQgetvalue");
  bind(pq.getlength, "PQgetlength");
  bind(pq.getisnull, "PQgetisnull");
  bind(pq.ftype, "PQftype");
  bind(pq.cmdTuples, "PQcmdTuples");
  if (!all) {
    snprintf(pq.problem, sizeof pq.problem, "%s is not a usable libpq: functions are missing", tried);
    return false;
  }
  pq.loaded = true;
  return true;
}

// ------------------------------------------------------------- datetimes --

// Days since 0001-01-01 for a proleptic Gregorian date (Howard Hinnant's
// days_from_civil, moved from 1970 to year 1).
int64_t daysOf(int64_t year, int64_t month, int64_t day) {
  year -= month <= 2;
  const int64_t era = (year >= 0 ? year : year - 399) / 400;
  const int64_t yearOfEra = year - era * 400;
  const int64_t dayOfYear = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const int64_t dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
  return era * 146097 + dayOfEra - 719468 + 719162;
}

void civilOf(int64_t days, int &year, int &month, int &day) {
  const int64_t z = days - 719162 + 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const int64_t dayOfEra = z - era * 146097;
  const int64_t yearOfEra = (dayOfEra - dayOfEra / 1460 + dayOfEra / 36524 - dayOfEra / 146096) / 365;
  const int64_t dayOfYear = dayOfEra - (365 * yearOfEra + yearOfEra / 4 - yearOfEra / 100);
  const int64_t mp = (5 * dayOfYear + 2) / 153;
  day = (int)(dayOfYear - (153 * mp + 2) / 5 + 1);
  month = (int)(mp < 10 ? mp + 3 : mp - 9);
  year = (int)(yearOfEra + era * 400 + (month <= 2));
}

const int64_t dayNanos = 86400000000000LL;

// "YYYY-MM-DD HH:MM:SS.fff": what both databases store. Milliseconds, as
// Postgres's TIMESTAMP(3) keeps; the rest is dropped.
bool formatDateTime(int64_t days, int64_t nanos, char *out, size_t size) {
  if (days < 0 || days > 3652058 || nanos < 0 || nanos >= dayNanos) return false;
  int year, month, day;
  civilOf(days, year, month, day);
  const int64_t ms = nanos / 1000000;
  snprintf(out, size, "%04d-%02d-%02d %02d:%02d:%02d.%03d", year, month, day, (int)(ms / 3600000),
           (int)(ms / 60000 % 60), (int)(ms / 1000 % 60), (int)(ms % 1000));
  return true;
}

int digits(const char *&p, const char *end, int count) {
  int value = 0;
  for (int i = 0; i < count; ++i) {
    if (p >= end || *p < '0' || *p > '9') return -1;
    value = value * 10 + (*p++ - '0');
  }
  return value;
}

// Reads "YYYY-MM-DD", optionally followed by " HH:MM[:SS[.fraction]]" (or
// 'T' for the space) and an ignored "Z" or "+00". False for anything else
// or a value outside the calendar.
bool parseDateTime(const char *text, size_t length, int64_t &days, int64_t &nanos) {
  const char *p = text, *end = text + length;
  const int year = digits(p, end, 4);
  if (year < 1 || p >= end || *p++ != '-') return false;
  const int month = digits(p, end, 2);
  if (month < 1 || month > 12 || p >= end || *p++ != '-') return false;
  const int day = digits(p, end, 2);
  static const int lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  if (day < 1 || day > lengths[month - 1] + (month == 2 && leap)) return false;
  int64_t hour = 0, minute = 0, second = 0, fraction = 0;
  if (p < end && (*p == ' ' || *p == 'T')) {
    ++p;
    hour = digits(p, end, 2);
    if (hour < 0 || hour > 23 || p >= end || *p++ != ':') return false;
    minute = digits(p, end, 2);
    if (minute < 0 || minute > 59) return false;
    if (p < end && *p == ':') {
      ++p;
      second = digits(p, end, 2);
      if (second < 0 || second > 59) return false;
      if (p < end && *p == '.') {
        ++p;
        int64_t scale = 100000000;
        if (p >= end || *p < '0' || *p > '9') return false;
        while (p < end && *p >= '0' && *p <= '9') {
          fraction += (*p++ - '0') * scale;
          scale /= 10;
        }
      }
    }
  }
  if (p < end && (*p == 'Z' || !strncmp(p, "+00", (size_t)(end - p) < 3 ? (size_t)(end - p) : 3))) p = end;
  if (p != end) return false;
  days = daysOf(year, month, day);
  nanos = ((hour * 60 + minute) * 60 + second) * 1000000000LL + fraction;
  return true;
}

// ---------------------------------------------------------------- params --

enum ParamType { NullParam, LongParam, DoubleParam, BoolParam, TextParam, BytesParam, DateTimeParam };

struct Param {
  int type;
  int64_t number;
  double real;
  size_t at, size;  // text, bytes, datetime: in Params::bytes
};

}  // namespace

struct DuckDbParams {
  Param *items = nullptr;
  int count = 0, capacity = 0;
  char *bytes = nullptr;
  size_t size = 0, room = 0;
  bool broken = false;  // out of memory, or a datetime outside the calendar
};

namespace {

Param *addParam(DuckDbParams *p, int type) {
  if (!p || p->broken) return nullptr;
  if (p->count == p->capacity) {
    int capacity = p->capacity ? p->capacity * 2 : 8;
    Param *grown = (Param *)realloc(p->items, sizeof(Param) * (size_t)capacity);
    if (!grown) {
      p->broken = true;
      return nullptr;
    }
    p->items = grown;
    p->capacity = capacity;
  }
  Param *param = &p->items[p->count++];
  memset(param, 0, sizeof *param);
  param->type = type;
  return param;
}

bool keepBytes(DuckDbParams *p, Param *param, const void *data, size_t size) {
  if (p->size + size + 1 > p->room) {
    size_t room = p->room ? p->room * 2 : 256;
    while (room < p->size + size + 1) room *= 2;
    char *grown = (char *)realloc(p->bytes, room);
    if (!grown) {
      p->broken = true;
      --p->count;
      return false;
    }
    p->bytes = grown;
    p->room = room;
  }
  param->at = p->size;
  param->size = size;
  if (size) memcpy(p->bytes + p->size, data, size);
  p->size += size;
  p->bytes[p->size++] = 0;  // text is handed to C APIs that want it terminated
  return true;
}

// ------------------------------------------------------------ connection --

struct Translation {
  char *sql;
  size_t length;
  uint64_t hash;
  DuckSqlOutput out;
  const char **statements;   // into out.text
  sqlite3_stmt **prepared;   // SQLite: per statement, null when not prepared or lent to a cursor
  int refs;                  // the cache's and each open cursor's
  bool changesSchema;        // CREATE, ALTER, DROP: other translations may be stale after it
  Translation *next;
};

enum Driver { SQLite = 1, Postgres = 2 };

const int cacheBuckets = 64, cacheMost = 256;

}  // namespace

struct DuckDbConnection {
  int driver = 0;
  sqlite3 *lite = nullptr;
  PGconn *pg = nullptr;
  Problem problem;
  Lock lock;
  Translation *cache[cacheBuckets] = {};
  int cached = 0;
  int depth = 0;  // transactions: 1 is BEGIN, more are savepoints
  int refs = 0;   // the program's handle and each open SQLite cursor
  bool closed = false;
};

namespace {

uint64_t hashOf(const char *text, size_t length) {
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < length; ++i) h = (h ^ (unsigned char)text[i]) * 1099511628211ULL;
  return h;
}

void release(Translation *t) {
  if (!t || --t->refs > 0) return;
  for (int i = 0; i < t->out.statements; ++i)
    if (t->prepared && t->prepared[i]) sqlite3_finalize(t->prepared[i]);
  free(t->prepared);
  free(t->statements);
  duck_sql_release(&t->out);
  free(t->sql);
  free(t);
}

void clearCache(DuckDbConnection *db) {
  for (Translation *&bucket : db->cache) {
    while (bucket) {
      Translation *next = bucket->next;
      release(bucket);
      bucket = next;
    }
  }
  db->cached = 0;
}

// The unique keys of a table, for the translator's ON DUPLICATE KEY UPDATE,
// REPLACE and INSERT IGNORE: "a,b;c", each list in index column order.
int postgresKeys(void *context, const char *table, char *out, size_t size) {
  DuckDbConnection *db = (DuckDbConnection *)context;
  char quoted[300];
  snprintf(quoted, sizeof quoted, "\"%s\"", table);
  const char *values[] = {quoted};
  PGresult *r = pq.execParams(db->pg,
                              "SELECT string_agg(a.attname, ',' ORDER BY k.n) FROM pg_index i "
                              "CROSS JOIN LATERAL unnest(i.indkey) WITH ORDINALITY AS k(attnum, n) "
                              "JOIN pg_attribute a ON a.attrelid = i.indrelid AND a.attnum = k.attnum "
                              "WHERE i.indrelid = to_regclass($1) AND i.indisunique "
                              "GROUP BY i.indexrelid ORDER BY i.indexrelid",
                              1, nullptr, values, nullptr, nullptr, 0);
  if (!r) return 0;
  int found = 0;
  if (pq.resultStatus(r) == PGRES_TUPLES_OK) {
    const int rows = pq.ntuples(r);
    size_t used = 0;
    out[0] = 0;
    for (int i = 0; i < rows; ++i) {
      used += (size_t)snprintf(out + used, used < size ? size - used : 0, "%s%s", i ? ";" : "", pq.getvalue(r, i, 0));
      if (used >= size) break;
    }
    found = rows > 0;
    if (!found) {
      // No unique key at all: the table may still exist.
      PGresult *e = pq.execParams(db->pg, "SELECT to_regclass($1) IS NOT NULL", 1, nullptr, values, nullptr, nullptr, 0);
      found = e && pq.resultStatus(e) == PGRES_TUPLES_OK && pq.ntuples(e) == 1 && pq.getvalue(e, 0, 0)[0] == 't';
      if (e) pq.clear(e);
    }
  }
  pq.clear(r);
  return found;
}

// The same for SQLite: the primary key, then each other unique index.
int sqliteKeys(void *context, const char *table, char *out, size_t size) {
  DuckDbConnection *db = (DuckDbConnection *)context;
  size_t used = 0;
  out[0] = 0;
  bool exists = false;
  auto add = [&](const char *text, bool newKey) {
    if (used >= size) return;
    used += (size_t)snprintf(out + used, size - used, "%s%s", newKey ? (used ? ";" : "") : ",", text);
  };
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db->lite, "SELECT name, pk FROM pragma_table_info(?1) ORDER BY pk", -1, &st, nullptr) != SQLITE_OK)
    return 0;
  sqlite3_bind_text(st, 1, table, -1, SQLITE_STATIC);
  bool first = true;
  while (sqlite3_step(st) == SQLITE_ROW) {
    exists = true;
    if (sqlite3_column_int(st, 1) > 0) {
      add((const char *)sqlite3_column_text(st, 0), first);
      first = false;
    }
  }
  sqlite3_finalize(st);
  if (!exists) return 0;
  if (sqlite3_prepare_v2(db->lite,
                         "SELECT il.name, ii.name FROM pragma_index_list(?1) AS il, pragma_index_info(il.name) AS ii "
                         "WHERE il.\"unique\" AND il.origin <> 'pk' AND NOT il.partial ORDER BY il.seq, ii.seqno",
                         -1, &st, nullptr) != SQLITE_OK)
    return 1;
  sqlite3_bind_text(st, 1, table, -1, SQLITE_STATIC);
  char index[256] = "";
  while (sqlite3_step(st) == SQLITE_ROW) {
    const char *name = (const char *)sqlite3_column_text(st, 0);
    const bool next = strcmp(index, name) != 0;
    if (next) snprintf(index, sizeof index, "%s", name);
    add((const char *)sqlite3_column_text(st, 1), next);
  }
  sqlite3_finalize(st);
  return 1;
}

bool startsWord(const char *text, const char *word) {
  size_t n = strlen(word);
  return !strncmp(text, word, n) && (text[n] == ' ' || text[n] == 0);
}

// The cached translation of sql, or a new one; null with db->problem set when
// the SQL does not translate.
Translation *translate(DuckDbConnection *db, const char *sql, size_t length) {
  const uint64_t hash = hashOf(sql, length);
  Translation **bucket = &db->cache[hash % cacheBuckets];
  for (Translation *t = *bucket; t; t = t->next)
    if (t->hash == hash && t->length == length && !memcmp(t->sql, sql, length)) return t;

  Translation *t = (Translation *)calloc(1, sizeof *t);
  if (!t) {
    report(db->problem, Other, "", "out of memory");
    return nullptr;
  }
  if (!duck_sql_translate(sql, length, db->driver == SQLite ? DUCK_SQL_SQLITE : DUCK_SQL_POSTGRES,
                          db->driver == Postgres ? postgresKeys : sqliteKeys, db, &t->out)) {
    report(db->problem, Syntax, "", "%s", t->out.error);
    db->problem.line = t->out.line;
    db->problem.column = t->out.column;
    free(t);
    return nullptr;
  }
  t->sql = (char *)malloc(length + 1);
  t->statements = (const char **)calloc((size_t)t->out.statements, sizeof(char *));
  t->prepared = (sqlite3_stmt **)calloc((size_t)t->out.statements, sizeof(sqlite3_stmt *));
  if (!t->sql || !t->statements || !t->prepared) {
    free(t->sql);
    free(t->statements);
    free(t->prepared);
    duck_sql_release(&t->out);
    free(t);
    report(db->problem, Other, "", "out of memory");
    return nullptr;
  }
  memcpy(t->sql, sql, length);
  t->sql[length] = 0;
  t->length = length;
  t->hash = hash;
  const char *p = t->out.text;
  for (int i = 0; i < t->out.statements; ++i) {
    t->statements[i] = p;
    if (startsWord(p, "CREATE") || startsWord(p, "ALTER") || startsWord(p, "DROP")) t->changesSchema = true;
    p += strlen(p) + 1;
  }
  if (db->cached >= cacheMost) clearCache(db);
  t->refs = 1;
  t->next = *bucket;
  *bucket = t;
  ++db->cached;
  return t;
}

void sqliteProblem(DuckDbConnection *db, int code) {
  char number[16];
  snprintf(number, sizeof number, "%d", code);
  report(db->problem, sqliteError(code), number, "%s", sqlite3_errmsg(db->lite));
}

void postgresProblem(DuckDbConnection *db, PGresult *r) {
  if (!r) {
    report(db->problem, Connection, "08006", "%s", pq.errorMessage(db->pg));
    return;
  }
  const char *state = pq.resultErrorField(r, PG_DIAG_SQLSTATE);
  const char *message = pq.resultErrorMessage(r);
  // libpq prefixes "ERROR:  "; Duck's messages are the reason alone.
  if (!strncmp(message, "ERROR:  ", 8)) message += 8;
  report(db->problem, postgresError(state), state, "%s", message);
}

// Binds the statement's parameters (script parameters first..first+count-1).
bool bindSqlite(DuckDbConnection *db, sqlite3_stmt *stmt, const DuckDbParams *params, int first, int count) {
  for (int k = 0; k < count; ++k) {
    const Param &p = params->items[first + k];
    int rc;
    switch (p.type) {
    case LongParam:
    case BoolParam:
      rc = sqlite3_bind_int64(stmt, k + 1, p.number);
      break;
    case DoubleParam:
      rc = sqlite3_bind_double(stmt, k + 1, p.real);
      break;
    case TextParam:
    case DateTimeParam:
      rc = sqlite3_bind_text(stmt, k + 1, params->bytes + p.at, (int)p.size, SQLITE_STATIC);
      break;
    case BytesParam:
      rc = sqlite3_bind_blob(stmt, k + 1, params->bytes + p.at, (int)p.size, SQLITE_STATIC);
      break;
    default:
      rc = sqlite3_bind_null(stmt, k + 1);
      break;
    }
    if (rc != SQLITE_OK && rc != SQLITE_RANGE) {
      sqliteProblem(db, rc);
      return false;
    }
  }
  return true;
}

bool checkParams(DuckDbConnection *db, Translation *t, const DuckDbParams *params) {
  const int given = params ? params->count : 0;
  if (params && params->broken) {
    report(db->problem, Other, "", "the parameters could not be stored: out of memory, or a datetime out of range");
    return false;
  }
  if (given != t->out.params) {
    report(db->problem, Syntax, "", "the statement has %d ? parameter%s but %d %s given", t->out.params,
           t->out.params == 1 ? "" : "s", given, given == 1 ? "was" : "were");
    return false;
  }
  return true;
}

// A statement of t, ready to step: the cached one when it is free, or a new
// one that the caller finalizes (owned = true).
sqlite3_stmt *sqliteStatement(DuckDbConnection *db, Translation *t, int i, bool &owned) {
  owned = false;
  sqlite3_stmt *stmt = t->prepared[i];
  if (stmt) {
    t->prepared[i] = nullptr;
    owned = true;
    return stmt;
  }
  const int rc = sqlite3_prepare_v3(db->lite, t->statements[i], -1, SQLITE_PREPARE_PERSISTENT, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    sqliteProblem(db, rc);
    return nullptr;
  }
  owned = true;
  return stmt;
}

// Gives a statement back to t's slot, or finalizes it if the slot is taken.
void giveBack(Translation *t, int i, sqlite3_stmt *stmt) {
  if (!stmt) return;
  sqlite3_reset(stmt);
  sqlite3_clear_bindings(stmt);
  if (!t->prepared[i])
    t->prepared[i] = stmt;
  else
    sqlite3_finalize(stmt);
}

// Text parameters for libpq, kept for one call.
struct PgArguments {
  const char **values = nullptr;
  int *lengths = nullptr, *formats = nullptr;
  Oid *types = nullptr;
  char *numbers = nullptr;  // 32 bytes per parameter for numbers as text
};

void freeArguments(PgArguments &a) {
  free(a.values);
  free(a.lengths);
  free(a.formats);
  free(a.types);
  free(a.numbers);
}

bool pgArguments(DuckDbConnection *db, const DuckDbParams *params, int first, int count, PgArguments &a) {
  if (!count) return true;
  a.values = (const char **)calloc((size_t)count, sizeof(char *));
  a.lengths = (int *)calloc((size_t)count, sizeof(int));
  a.formats = (int *)calloc((size_t)count, sizeof(int));
  a.types = (Oid *)calloc((size_t)count, sizeof(Oid));
  a.numbers = (char *)calloc((size_t)count, 32);
  if (!a.values || !a.lengths || !a.formats || !a.types || !a.numbers) {
    report(db->problem, Other, "", "out of memory");
    return false;
  }
  for (int k = 0; k < count; ++k) {
    const Param &p = params->items[first + k];
    char *number = a.numbers + 32 * k;
    switch (p.type) {
    case LongParam:
      snprintf(number, 32, "%lld", (long long)p.number);
      a.values[k] = number;
      a.types[k] = Int8Oid;
      break;
    case BoolParam:
      a.values[k] = p.number ? "t" : "f";
      a.types[k] = BoolOid;
      break;
    case DoubleParam:
      snprintf(number, 32, "%.17g", p.real);
      a.values[k] = number;
      a.types[k] = Float8Oid;
      break;
    case TextParam:
      a.values[k] = params->bytes + p.at;
      break;  // type left to Postgres, so text fits any column
    case DateTimeParam:
      a.values[k] = params->bytes + p.at;
      a.types[k] = TimestampOid;
      break;
    case BytesParam:
      a.values[k] = params->bytes + p.at;
      a.lengths[k] = (int)p.size;
      a.formats[k] = 1;
      a.types[k] = ByteaOid;
      break;
    default:
      a.values[k] = nullptr;
      break;
    }
  }
  return true;
}

PGresult *pgRun(DuckDbConnection *db, Translation *t, int i, const DuckDbParams *params) {
  PgArguments a;
  if (!pgArguments(db, params, t->out.first[i], t->out.count[i], a)) {
    freeArguments(a);
    return nullptr;
  }
  PGresult *r = pq.execParams(db->pg, t->statements[i], t->out.count[i], a.types, a.values, a.lengths, a.formats, 0);
  freeArguments(a);
  const int status = r ? pq.resultStatus(r) : -1;
  if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK && status != PGRES_EMPTY_QUERY) {
    postgresProblem(db, r);
    if (r) pq.clear(r);
    return nullptr;
  }
  return r;
}

// Runs statements from..to-1 of t, adding the rows they change to changed.
bool runStatements(DuckDbConnection *db, Translation *t, int from, int to, const DuckDbParams *params, int64_t &changed) {
  for (int i = from; i < to; ++i) {
    if (db->driver == SQLite) {
      bool owned;
      sqlite3_stmt *stmt = sqliteStatement(db, t, i, owned);
      if (!stmt) return false;
      if (!bindSqlite(db, stmt, params, t->out.first[i], t->out.count[i])) {
        giveBack(t, i, stmt);
        return false;
      }
      int rc;
      while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      }
      if (rc != SQLITE_DONE) {
        sqliteProblem(db, sqlite3_extended_errcode(db->lite));
        giveBack(t, i, stmt);
        return false;
      }
      if (!sqlite3_stmt_readonly(stmt)) changed += sqlite3_changes64(db->lite);
      giveBack(t, i, stmt);
    } else {
      PGresult *r = pgRun(db, t, i, params);
      if (!r) return false;
      const char *tuples = pq.cmdTuples(r);
      if (tuples && *tuples) changed += strtoll(tuples, nullptr, 10);
      pq.clear(r);
    }
  }
  return true;
}

bool plainExec(DuckDbConnection *db, const char *sql) {
  if (db->driver == SQLite) {
    const int rc = sqlite3_exec(db->lite, sql, nullptr, nullptr, nullptr);
    if (rc != SQLITE_OK) {
      sqliteProblem(db, sqlite3_extended_errcode(db->lite));
      return false;
    }
    return true;
  }
  PGresult *r = pq.exec(db->pg, sql);
  if (!r || pq.resultStatus(r) != PGRES_COMMAND_OK) {
    postgresProblem(db, r);
    if (r) pq.clear(r);
    return false;
  }
  pq.clear(r);
  return true;
}

}  // namespace

// ---------------------------------------------------------------- cursor --

struct DuckDbRows {
  int driver;
  Problem problem;
  DuckDbConnection *db;      // SQLite: kept alive while the cursor steps
  sqlite3_stmt *stmt;
  Translation *translation;  // SQLite: the statement goes back to it
  int statement;
  PGresult *result;          // Postgres: every row, fetched at once
  int row, rows;
  bool onRow, done;
  char *scratch;             // decoded bytea, or a boolean as text
  size_t scratchSize;
};

namespace {

// Frees a connection that the program has closed and no cursor needs.
void destroyConnection(DuckDbConnection *db) {
  clearCache(db);
  if (db->lite) sqlite3_close_v2(db->lite);
  if (db->pg) pq.finish(db->pg);
  db->lock.destroy();
  free(db);
}

DuckDbRows *newRows(DuckDbConnection *db) {
  DuckDbRows *rows = (DuckDbRows *)calloc(1, sizeof(DuckDbRows));
  if (!rows) return nullptr;
  rows->driver = db->driver;
  rows->row = -1;
  return rows;
}

void finishRows(DuckDbRows *rows) {
  if (DuckDbConnection *db = rows->db) {
    // Resetting the statement touches the connection.
    db->lock.enter();
    giveBack(rows->translation, rows->statement, rows->stmt);
    release(rows->translation);
    const bool last = --db->refs == 0;
    db->lock.leave();
    if (last) destroyConnection(db);
    rows->db = nullptr;
    rows->stmt = nullptr;
    rows->translation = nullptr;
  }
  if (rows->result) {
    pq.clear(rows->result);
    rows->result = nullptr;
  }
  rows->onRow = false;
  rows->done = true;
}

bool scratch(DuckDbRows *rows, size_t size) {
  if (size <= rows->scratchSize) return true;
  char *grown = (char *)realloc(rows->scratch, size);
  if (!grown) return false;
  rows->scratch = grown;
  rows->scratchSize = size;
  return true;
}

bool column(DuckDbRows *rows, int index) {
  if (!rows || !rows->onRow || index < 0) return false;
  if (rows->driver == SQLite) return index < sqlite3_column_count(rows->stmt);
  return index < pq.nfields(rows->result);
}

int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Postgres numbers as text: whole numbers exactly, others truncated toward
// zero as SQLite does.
int64_t pgLong(const char *text) {
  if (text[0] == 't') return 1;
  if (text[0] == 'f') return 0;
  char *end;
  const long long whole = strtoll(text, &end, 10);
  if (*end == '.' || *end == 'e' || *end == 'E') return (int64_t)strtod(text, nullptr);
  return whole;
}

}  // namespace

// ------------------------------------------------------------------- API --

extern "C" {

// Opens a connection. Always returns a handle (null only when out of memory):
// check duck_db_is_open, and duck_db_message for why it is not.
DuckDbConnection *duck_db_open(const char *url, int64_t length) {
  DuckDbConnection *db = (DuckDbConnection *)calloc(1, sizeof(DuckDbConnection));
  if (!db) return nullptr;
  db->lock.init();
  db->refs = 1;
  if (!url || length < 0) length = 0;
  char *text = (char *)malloc((size_t)length + 1);
  if (!text) {
    report(db->problem, Other, "", "out of memory");
    return db;
  }
  if (length) memcpy(text, url, (size_t)length);
  text[length] = 0;

  if (!strncmp(text, "sqlite:", 7)) {
    db->driver = SQLite;
    const char *path = text + 7;
    if (!*path) {
      report(db->problem, Connection, "", "sqlite: needs a file path, or :memory:");
    } else {
      const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_EXRESCODE;
      const int rc = sqlite3_open_v2(path, &db->lite, flags, nullptr);
      if (rc != SQLITE_OK) {
        char number[16];
        snprintf(number, sizeof number, "%d", rc);
        report(db->problem, Connection, number, "%s: %s", path, db->lite ? sqlite3_errmsg(db->lite) : sqlite3_errstr(rc));
        sqlite3_close_v2(db->lite);
        db->lite = nullptr;
      } else {
        // MySQL's rules where SQLite's differ: foreign keys hold, LIKE compares
        // case-sensitively like = does, and a busy database is waited for.
        const bool memory = !strcmp(path, ":memory:");
        sqlite3_busy_timeout(db->lite, 5000);
        if (!plainExec(db, memory ? "PRAGMA foreign_keys = ON; PRAGMA case_sensitive_like = ON"
                                  : "PRAGMA foreign_keys = ON; PRAGMA case_sensitive_like = ON; "
                                    "PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL")) {
          sqlite3_close_v2(db->lite);
          db->lite = nullptr;
        }
      }
    }
  } else if (!strncmp(text, "postgres://", 11) || !strncmp(text, "postgresql://", 13)) {
    db->driver = Postgres;
    if (!loadLibPq()) {
      report(db->problem, Connection, "", "%s", pq.problem);
    } else {
      db->pg = pq.connectdb(text);
      if (!db->pg || pq.status(db->pg) != CONNECTION_OK) {
        report(db->problem, Connection, "08001", "%s", db->pg ? pq.errorMessage(db->pg) : "out of memory");
        if (db->pg) pq.finish(db->pg);
        db->pg = nullptr;
      } else if (pq.setClientEncoding(db->pg, "UTF8") != 0 ||
                 !plainExec(db, "SET TIME ZONE 'UTC'; SET client_min_messages TO WARNING")) {
        if (!db->problem.error) report(db->problem, Connection, "", "%s", pq.errorMessage(db->pg));
        pq.finish(db->pg);
        db->pg = nullptr;
      }
    }
  } else {
    report(db->problem, Connection, "",
           "the connection string starts with sqlite: or postgres:// to say which database it is");
  }
  free(text);
  return db;
}

int duck_db_is_open(DuckDbConnection *db) { return db && !db->closed && (db->lite || db->pg) ? 1 : 0; }

// 1 for SQLite, 2 for Postgres, 0 when the string named neither.
int duck_db_driver(DuckDbConnection *db) { return db ? db->driver : 0; }

// Statements hold the connection: it stays allocated (though closed) until
// the last of them is released.
void duck_db_retain(DuckDbConnection *db) {
  if (!db) return;
  Held held(db->lock);
  ++db->refs;
}

void duck_db_release(DuckDbConnection *db) {
  if (!db) return;
  db->lock.enter();
  const bool last = --db->refs == 0;
  db->lock.leave();
  if (last) destroyConnection(db);
}

void duck_db_close(DuckDbConnection *db) {
  if (!db || db->closed) return;
  db->lock.enter();
  db->closed = true;
  const bool last = --db->refs == 0;
  db->lock.leave();
  if (last) destroyConnection(db);
}

// The last call's problem. Each call that can fail clears it first.
int duck_db_error(DuckDbConnection *db) { return db ? db->problem.error : Connection; }
const char *duck_db_message(DuckDbConnection *db, int64_t &size) {
  const char *text = db ? db->problem.message : "out of memory";
  size = (int64_t)strlen(text);
  return text;
}
const char *duck_db_code(DuckDbConnection *db, int64_t &size) {
  const char *text = db ? db->problem.code : "";
  size = (int64_t)strlen(text);
  return text;
}
int duck_db_line(DuckDbConnection *db) { return db ? db->problem.line : 0; }
int duck_db_column(DuckDbConnection *db) { return db ? db->problem.column : 0; }

// ---- parameters ----

DuckDbParams *duck_db_params_create() { return (DuckDbParams *)calloc(1, sizeof(DuckDbParams)); }

void duck_db_params_release(DuckDbParams *p) {
  if (!p) return;
  free(p->items);
  free(p->bytes);
  free(p);
}

void duck_db_params_clear(DuckDbParams *p) {
  if (!p) return;
  p->count = 0;
  p->size = 0;
  p->broken = false;
}

int duck_db_params_count(DuckDbParams *p) { return p ? p->count : 0; }

void duck_db_params_long(DuckDbParams *p, int64_t value) {
  if (Param *param = addParam(p, LongParam)) param->number = value;
}

void duck_db_params_double(DuckDbParams *p, double value) {
  if (Param *param = addParam(p, DoubleParam)) param->real = value;
}

void duck_db_params_bool(DuckDbParams *p, int value) {
  if (Param *param = addParam(p, BoolParam)) param->number = value ? 1 : 0;
}

void duck_db_params_null(DuckDbParams *p) { addParam(p, NullParam); }

// UTF-8 text. An embedded zero byte is refused: Postgres cannot store one.
void duck_db_params_text(DuckDbParams *p, const char *text, int64_t size) {
  if (size < 0 || (!text && size)) size = 0;
  if (size && memchr(text, 0, (size_t)size)) {
    if (p) p->broken = true;
    return;
  }
  if (Param *param = addParam(p, TextParam)) keepBytes(p, param, text, (size_t)size);
}

void duck_db_params_bytes(DuckDbParams *p, const void *data, int64_t size) {
  if (size < 0 || (!data && size)) {
    if (p) p->broken = true;
    return;
  }
  if (Param *param = addParam(p, BytesParam)) keepBytes(p, param, data, (size_t)size);
}

// days since 0001-01-01 and nanoseconds since midnight, like Duck's datetime.
void duck_db_params_datetime(DuckDbParams *p, int64_t days, int64_t nanos) {
  char text[32];
  if (!formatDateTime(days, nanos, text, sizeof text)) {
    if (p) p->broken = true;
    return;
  }
  if (Param *param = addParam(p, DateTimeParam)) keepBytes(p, param, text, strlen(text));
}

// ---- statements ----

// Checks sql and prepares it, so a mistake shows before the statement first
// runs. 1 when it is ready; otherwise duck_db_line and duck_db_column say
// where a translation problem is.
int duck_db_prepare(DuckDbConnection *db, const char *sql, int64_t length) {
  if (!duck_db_is_open(db)) return 0;
  Held held(db->lock);
  clear(db->problem);
  Translation *t = translate(db, sql, length < 0 ? 0 : (size_t)length);
  if (!t) return 0;
  if (db->driver == SQLite && !t->changesSchema) {
    // Statements after a CREATE may name what it creates: those are checked when run.
    for (int i = 0; i < t->out.statements; ++i) {
      bool owned;
      sqlite3_stmt *stmt = sqliteStatement(db, t, i, owned);
      if (!stmt) return 0;
      giveBack(t, i, stmt);
    }
  }
  return 1;
}

// Runs every statement of sql. The rows they changed, or -1.
int64_t duck_db_execute(DuckDbConnection *db, const char *sql, int64_t length, DuckDbParams *params) {
  if (!duck_db_is_open(db)) return -1;
  Held held(db->lock);
  clear(db->problem);
  Translation *t = translate(db, sql, length < 0 ? 0 : (size_t)length);
  if (!t || !checkParams(db, t, params)) return -1;
  ++t->refs;
  int64_t changed = 0;
  const bool ok = runStatements(db, t, 0, t->out.statements, params, changed);
  const bool schema = t->changesSchema;
  release(t);
  if (schema) clearCache(db);
  return ok ? changed : -1;
}

// Runs sql; the rows of its last statement come from the cursor. Always
// returns a cursor (null only when out of memory): a failed one has no rows
// and says why.
DuckDbRows *duck_db_query(DuckDbConnection *db, const char *sql, int64_t length, DuckDbParams *params) {
  if (!db) return nullptr;
  DuckDbRows *rows = newRows(db);
  if (!rows) return nullptr;
  rows->done = true;
  if (!duck_db_is_open(db)) {
    report(rows->problem, Connection, "", db->closed ? "the connection is closed" : "the connection is not open");
    return rows;
  }
  Held held(db->lock);
  clear(db->problem);
  Translation *t = translate(db, sql, length < 0 ? 0 : (size_t)length);
  if (!t || !checkParams(db, t, params)) {
    rows->problem = db->problem;
    return rows;
  }
  ++t->refs;
  int64_t changed = 0;
  const int last = t->out.statements - 1;
  bool ok = runStatements(db, t, 0, last, params, changed);
  if (ok && db->driver == SQLite) {
    bool owned;
    sqlite3_stmt *stmt = sqliteStatement(db, t, last, owned);
    ok = stmt && bindSqlite(db, stmt, params, t->out.first[last], t->out.count[last]);
    if (ok) {
      rows->stmt = stmt;
      rows->translation = t;
      rows->statement = last;
      rows->db = db;
      ++db->refs;
      rows->done = false;
      t = nullptr;  // the cursor keeps the reference
    } else if (stmt) {
      giveBack(t, last, stmt);
    }
  } else if (ok) {
    PGresult *r = pgRun(db, t, last, params);
    ok = r != nullptr;
    if (ok) {
      rows->result = r;
      rows->rows = pq.ntuples(r);
      rows->done = false;
    }
  }
  if (!ok) rows->problem = db->problem;
  if (t) {
    const bool schema = t->changesSchema;
    release(t);
    if (schema) clearCache(db);
  }
  return rows;
}

// ---- transactions ----

// BEGIN (BEGIN IMMEDIATE on SQLite, so a writer waits at the start instead of
// failing at its first write), or a savepoint inside a transaction.
int duck_db_begin(DuckDbConnection *db) {
  if (!duck_db_is_open(db)) return 0;
  Held held(db->lock);
  clear(db->problem);
  char sql[48];
  if (db->depth == 0)
    snprintf(sql, sizeof sql, "%s", db->driver == SQLite ? "BEGIN IMMEDIATE" : "BEGIN");
  else
    snprintf(sql, sizeof sql, "SAVEPOINT duck_%d", db->depth);
  if (!plainExec(db, sql)) return 0;
  ++db->depth;
  return 1;
}

int duck_db_commit(DuckDbConnection *db) {
  if (!duck_db_is_open(db) || db->depth == 0) return 0;
  Held held(db->lock);
  clear(db->problem);
  char sql[48];
  if (db->depth == 1)
    snprintf(sql, sizeof sql, "COMMIT");
  else
    snprintf(sql, sizeof sql, "RELEASE SAVEPOINT duck_%d", db->depth - 1);
  if (plainExec(db, sql)) {
    --db->depth;
    return 1;
  }
  if (db->depth == 1) {
    // A failed COMMIT ends the transaction on Postgres; end it on SQLite too.
    Problem kept = db->problem;
    plainExec(db, "ROLLBACK");
    db->problem = kept;
    db->depth = 0;
  }
  return 0;
}

int duck_db_rollback(DuckDbConnection *db) {
  if (!duck_db_is_open(db) || db->depth == 0) return 0;
  Held held(db->lock);
  clear(db->problem);
  char sql[96];
  if (db->depth == 1)
    snprintf(sql, sizeof sql, "ROLLBACK");
  else
    snprintf(sql, sizeof sql, "ROLLBACK TO SAVEPOINT duck_%d; RELEASE SAVEPOINT duck_%d", db->depth - 1, db->depth - 1);
  const bool ok = plainExec(db, sql);
  --db->depth;
  return ok ? 1 : 0;
}

int duck_db_depth(DuckDbConnection *db) { return db ? db->depth : 0; }

// ---- cursor ----

// Moves to the next row: 1 when there is one, 0 at the end or on failure.
int duck_db_next(DuckDbRows *rows) {
  if (!rows || rows->done) return 0;
  if (rows->driver == SQLite) {
    rows->db->lock.enter();
    const int rc = sqlite3_step(rows->stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
      const int code = sqlite3_extended_errcode(rows->db->lite);
      char number[16];
      snprintf(number, sizeof number, "%d", code);
      report(rows->problem, sqliteError(code), number, "%s", sqlite3_errmsg(rows->db->lite));
    }
    rows->db->lock.leave();
    if (rc == SQLITE_ROW) {
      rows->onRow = true;
      return 1;
    }
    finishRows(rows);
    return 0;
  }
  if (++rows->row < rows->rows) {
    rows->onRow = true;
    return 1;
  }
  finishRows(rows);
  return 0;
}

int duck_db_failed(DuckDbRows *rows) { return !rows || rows->problem.error ? 1 : 0; }
int duck_db_rows_error(DuckDbRows *rows) { return rows ? rows->problem.error : Other; }
const char *duck_db_rows_message(DuckDbRows *rows, int64_t &size) {
  const char *text = rows ? rows->problem.message : "out of memory";
  size = (int64_t)strlen(text);
  return text;
}
int duck_db_rows_line(DuckDbRows *rows) { return rows ? rows->problem.line : 0; }
int duck_db_rows_column(DuckDbRows *rows) { return rows ? rows->problem.column : 0; }

int duck_db_columns(DuckDbRows *rows) {
  if (!rows || !rows->onRow) return 0;
  return rows->driver == SQLite ? sqlite3_column_count(rows->stmt) : pq.nfields(rows->result);
}

// What a column holds on this row: 0 null, 1 integer (booleans too), 2 real,
// 3 text, 4 bytes, 5 date and time (read as text on SQLite, where it is text).
int duck_db_column_kind(DuckDbRows *rows, int index) {
  if (!column(rows, index)) return 0;
  if (rows->driver == SQLite) {
    switch (sqlite3_column_type(rows->stmt, index)) {
    case SQLITE_INTEGER: return 1;
    case SQLITE_FLOAT: return 2;
    case SQLITE_TEXT: return 3;
    case SQLITE_BLOB: return 4;
    default: return 0;
    }
  }
  if (pq.getisnull(rows->result, rows->row, index)) return 0;
  switch (pq.ftype(rows->result, index)) {
  case BoolOid: case Int8Oid: case 21: case 23: case 26: return 1;
  case 700: case Float8Oid: case 1700: return 2;
  case ByteaOid: return 4;
  case 1082: case TimestampOid: case 1184: return 5;
  default: return 3;
  }
}

int duck_db_is_null(DuckDbRows *rows, int index) {
  if (!column(rows, index)) return 1;
  if (rows->driver == SQLite) return sqlite3_column_type(rows->stmt, index) == SQLITE_NULL;
  return pq.getisnull(rows->result, rows->row, index);
}

int64_t duck_db_get_long(DuckDbRows *rows, int index) {
  if (duck_db_is_null(rows, index)) return 0;
  if (rows->driver == SQLite) return sqlite3_column_int64(rows->stmt, index);
  return pgLong(pq.getvalue(rows->result, rows->row, index));
}

double duck_db_get_double(DuckDbRows *rows, int index) {
  if (duck_db_is_null(rows, index)) return 0.0;
  if (rows->driver == SQLite) return sqlite3_column_double(rows->stmt, index);
  const char *text = pq.getvalue(rows->result, rows->row, index);
  if (text[0] == 't') return 1.0;
  if (text[0] == 'f') return 0.0;
  return strtod(text, nullptr);
}

int duck_db_get_bool(DuckDbRows *rows, int index) {
  if (duck_db_is_null(rows, index)) return 0;
  if (rows->driver == SQLite) return sqlite3_column_double(rows->stmt, index) != 0.0;
  const char *text = pq.getvalue(rows->result, rows->row, index);
  if (text[0] == 't' || text[0] == 'f') return text[0] == 't';
  return strtod(text, nullptr) != 0.0;
}

// UTF-8 text, valid until the next call on the cursor. A Postgres boolean
// reads as 1 or 0, as it does on SQLite.
const char *duck_db_get_text(DuckDbRows *rows, int index, int64_t &size) {
  size = 0;
  if (duck_db_is_null(rows, index)) return "";
  if (rows->driver == SQLite) {
    const unsigned char *text = sqlite3_column_text(rows->stmt, index);
    size = sqlite3_column_bytes(rows->stmt, index);
    return text ? (const char *)text : "";
  }
  const char *text = pq.getvalue(rows->result, rows->row, index);
  size = pq.getlength(rows->result, rows->row, index);
  if (pq.ftype(rows->result, index) == BoolOid) {
    size = 1;
    return text[0] == 't' ? "1" : "0";
  }
  return text;
}

// Bytes, valid until the next call on the cursor.
const void *duck_db_get_bytes(DuckDbRows *rows, int index, int64_t &size) {
  size = 0;
  if (duck_db_is_null(rows, index)) return "";
  if (rows->driver == SQLite) {
    const void *data = sqlite3_column_blob(rows->stmt, index);
    size = sqlite3_column_bytes(rows->stmt, index);
    return data ? data : "";
  }
  const char *text = pq.getvalue(rows->result, rows->row, index);
  const int length = pq.getlength(rows->result, rows->row, index);
  if (pq.ftype(rows->result, index) != ByteaOid) {
    size = length;
    return text;
  }
  // bytea's text form is \x followed by two hex digits a byte.
  if (length < 2 || text[0] != '\\' || text[1] != 'x' || !scratch(rows, (size_t)(length - 2) / 2 + 1)) return "";
  size_t n = 0;
  for (int i = 2; i + 1 < length; i += 2) {
    const int high = hexValue(text[i]), low = hexValue(text[i + 1]);
    if (high < 0 || low < 0) return "";
    rows->scratch[n++] = (char)(high * 16 + low);
  }
  size = (int64_t)n;
  return rows->scratch;
}

// Copies up to size bytes of a column into data; returns the column's full
// length, so a caller can see that its buffer was too small.
int64_t duck_db_copy_bytes(DuckDbRows *rows, int index, void *data, int64_t size) {
  int64_t length;
  const void *bytes = duck_db_get_bytes(rows, index, length);
  if (data && size > 0) memcpy(data, bytes, (size_t)(size < length ? size : length));
  return length;
}

// A DATETIME column as days since 0001-01-01 and nanoseconds since midnight.
// 0 when it is null or not a date and time.
int duck_db_get_datetime(DuckDbRows *rows, int index, int64_t &days, int64_t &nanos) {
  days = 0;
  nanos = 0;
  if (duck_db_is_null(rows, index)) return 0;
  int64_t size;
  const char *text = duck_db_get_text(rows, index, size);
  return parseDateTime(text, (size_t)size, days, nanos) ? 1 : 0;
}

void duck_db_rows_close(DuckDbRows *rows) {
  if (!rows) return;
  finishRows(rows);
  free(rows->scratch);
  free(rows);
}

}  // extern "C"
