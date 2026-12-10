// C ABI of Duck's DB runtime (DB.cpp). Duck's DB.dk binds these; the test
// harness in Tests/DbCheck.cpp calls them directly.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DuckDbConnection DuckDbConnection;
typedef struct DuckDbParams DuckDbParams;
typedef struct DuckDbRows DuckDbRows;

DuckDbConnection *duck_db_open(const char *url, int64_t length);
int duck_db_is_open(DuckDbConnection *db);
int duck_db_driver(DuckDbConnection *db);
void duck_db_close(DuckDbConnection *db);
void duck_db_retain(DuckDbConnection *db);
void duck_db_release(DuckDbConnection *db);
int duck_db_error(DuckDbConnection *db);
const char *duck_db_message(DuckDbConnection *db, int64_t *size);
const char *duck_db_code(DuckDbConnection *db, int64_t *size);
int duck_db_line(DuckDbConnection *db);
int duck_db_column(DuckDbConnection *db);

DuckDbParams *duck_db_params_create(void);
void duck_db_params_release(DuckDbParams *p);
void duck_db_params_clear(DuckDbParams *p);
int duck_db_params_count(DuckDbParams *p);
void duck_db_params_long(DuckDbParams *p, int64_t value);
void duck_db_params_double(DuckDbParams *p, double value);
void duck_db_params_bool(DuckDbParams *p, int value);
void duck_db_params_null(DuckDbParams *p);
void duck_db_params_text(DuckDbParams *p, const char *text, int64_t size);
void duck_db_params_bytes(DuckDbParams *p, const void *data, int64_t size);
void duck_db_params_datetime(DuckDbParams *p, int64_t days, int64_t nanos);

int duck_db_prepare(DuckDbConnection *db, const char *sql, int64_t length);
int64_t duck_db_execute(DuckDbConnection *db, const char *sql, int64_t length, DuckDbParams *params);
DuckDbRows *duck_db_query(DuckDbConnection *db, const char *sql, int64_t length, DuckDbParams *params);
int duck_db_begin(DuckDbConnection *db);
int duck_db_commit(DuckDbConnection *db);
int duck_db_rollback(DuckDbConnection *db);
int duck_db_depth(DuckDbConnection *db);

int duck_db_next(DuckDbRows *rows);
int duck_db_failed(DuckDbRows *rows);
int duck_db_rows_error(DuckDbRows *rows);
const char *duck_db_rows_message(DuckDbRows *rows, int64_t *size);
int duck_db_rows_line(DuckDbRows *rows);
int duck_db_rows_column(DuckDbRows *rows);
int duck_db_columns(DuckDbRows *rows);
int duck_db_column_kind(DuckDbRows *rows, int index);
int duck_db_is_null(DuckDbRows *rows, int index);
int64_t duck_db_get_long(DuckDbRows *rows, int index);
double duck_db_get_double(DuckDbRows *rows, int index);
int duck_db_get_bool(DuckDbRows *rows, int index);
const char *duck_db_get_text(DuckDbRows *rows, int index, int64_t *size);
const void *duck_db_get_bytes(DuckDbRows *rows, int index, int64_t *size);
int64_t duck_db_copy_bytes(DuckDbRows *rows, int index, void *data, int64_t size);
int duck_db_get_datetime(DuckDbRows *rows, int index, int64_t *days, int64_t *nanos);
void duck_db_rows_close(DuckDbRows *rows);

#ifdef __cplusplus
}
#endif
