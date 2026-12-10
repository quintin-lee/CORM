#include "corm/corm.h"
#include "internal/corm_internal.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool logger_called = false;

static void
my_logger(corm_log_level_t level, const char* sql, uint64_t elapsed_us, void* user_data)
{
    (void)level;
    (void)elapsed_us;
    (void)user_data;
    if (sql && strstr(sql, "SELECT 1")) {
        logger_called = true;
    }
}

void
test_logger_interceptor(void)
{
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);
    corm_set_logger(db, my_logger, NULL);

    corm_exec(db, "SELECT 1");
    assert(logger_called == true);

    corm_close(db);
    printf("test_logger_interceptor PASSED\n");
}

typedef struct {
    int              calls;
    corm_log_level_t last_level;
    char             last_sql[256];
} crud_log_state_t;

static void
crud_logger(corm_log_level_t level, const char* sql, uint64_t elapsed_us, void* user_data)
{
    (void)elapsed_us;
    crud_log_state_t* st = (crud_log_state_t*)user_data;
    st->calls++;
    st->last_level = level;
    if (sql) {
        snprintf(st->last_sql, sizeof(st->last_sql), "%s", sql);
    } else {
        st->last_sql[0] = '\0';
    }
}

typedef struct {
    int64_t id;
    char    email[64];
    int     age;
} log_user_t;

static void
test_crud_logger_and_error_recording(void)
{
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db,
                     "CREATE TABLE log_users("
                     "id INTEGER PRIMARY KEY AUTOINCREMENT, "
                     "email TEXT UNIQUE NOT NULL, "
                     "age INTEGER)") == CORM_OK);

    corm_field_t fields[] = {
        CORM_FIELD(log_user_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(log_user_t, email, CORM_STRING, CORM_FLAG_UNIQUE | CORM_FLAG_NOT_NULL, NULL),
        CORM_FIELD(log_user_t, age, CORM_INT, 0, NULL),
    };
    corm_model_t model = {
        .table_name = "log_users",
        .fields = fields,
        .field_count = 3,
        .struct_size = sizeof(log_user_t),
    };
    assert(corm_register_model(db, &model) == CORM_OK);

    crud_log_state_t st = {0};
    corm_set_logger(db, crud_logger, &st);

    /* 1. corm_create_one invokes logger & resets error */
    log_user_t u1 = {.email = "alice@example.com", .age = 30};
    int64_t    id1 = 0;
    assert(corm_create_one(db, &model, &u1, &id1) == CORM_OK);
    assert(st.calls == 1);
    assert(st.last_level == CORM_LOG_INFO);
    assert(strstr(st.last_sql, "INSERT") != NULL);
    assert(corm_get_error(db)->code == CORM_OK);

    /* 2. Duplicate create failure sets error (code/sql/msg/os_errno) & CORM_LOG_ERROR */
    log_user_t dup = {.email = "alice@example.com", .age = 25};
    assert(corm_create_one(db, &model, &dup, NULL) == CORM_ERR_DUP);
    assert(st.calls == 2);
    assert(st.last_level == CORM_LOG_ERROR);
    const corm_error_t* e = corm_get_error(db);
    assert(e->code == CORM_ERR_DUP);
    assert(e->sql != NULL && strstr(e->sql, "INSERT") != NULL);
    assert(e->message != NULL && e->message[0] != '\0');
    assert(e->os_errno != 0);

    /* 3. corm_find / corm_query_count invoke logger & clear error */
    log_user_t found = {0};
    assert(corm_find_one(db, &model, "id = 1", &found) == CORM_OK);
    assert(st.calls == 3);
    assert(st.last_level == CORM_LOG_INFO);
    assert(strstr(st.last_sql, "SELECT") != NULL);
    assert(corm_get_error(db)->code == CORM_OK);

    corm_query_t* q_cnt = corm_query_new(db, &model);
    int64_t       cnt = 0;
    assert(corm_query_count(q_cnt, &cnt) == CORM_OK);
    corm_query_free(q_cnt);
    assert(cnt == 1);
    assert(st.calls == 4);

    /* 4. corm_update invokes logger */
    corm_query_t* q_upd = corm_query_new(db, &model);
    corm_query_set(q_upd, "age", (corm_value_t){.type = CORM_INT, .v.i = 31});
    corm_query_where(q_upd, "id = 1");
    int aff = 0;
    assert(corm_update(q_upd, &aff) == CORM_OK);
    corm_query_free(q_upd);
    assert(aff == 1);
    assert(st.calls == 5);
    assert(strstr(st.last_sql, "UPDATE") != NULL);

    /* 5. Batch insert & batch delete invoke logger */
    log_user_t batch[2] = {
        {.email = "b1@example.com", .age = 20},
        {.email = "b2@example.com", .age = 21},
    };
    int inserted = 0;
    assert(corm_create_batch(db, &model, batch, 2, 10, &inserted) == CORM_OK);
    assert(inserted == 2);
    assert(st.calls == 6);

    corm_find_one(db, &model, "email = 'b1@example.com'", &batch[0]);
    corm_find_one(db, &model, "email = 'b2@example.com'", &batch[1]);
    int before_del_calls = st.calls;
    int deleted = 0;
    assert(corm_delete_batch(db, &model, batch, 2, &deleted) == CORM_OK);
    assert(deleted == 2);
    assert(st.calls > before_del_calls);

    /* 6. corm_delete invokes logger */
    corm_query_t* q_del = corm_query_new(db, &model);
    corm_query_where(q_del, "id = 1");
    assert(corm_delete(q_del, &aff) == CORM_OK);
    corm_query_free(q_del);
    assert(aff == 1);

    corm_close(db);
    printf("test_crud_logger_and_error_recording PASSED\n");
}

static void*
mt_ops_worker(void* arg)
{
    corm_t* db = (corm_t*)arg;
    for (int i = 0; i < 20; i++) {
        corm_column_info_t* cols = NULL;
        int                 ccnt = 0;
        if (db->backend->describe_table) {
            if (db->backend->describe_table(db, "mt_t", &cols, &ccnt) == CORM_OK) {
                corm_column_info_free(cols, ccnt);
            }
        }
        corm_index_info_t* idxs = NULL;
        int                icnt = 0;
        if (db->backend->describe_indexes) {
            if (db->backend->describe_indexes(db, "mt_t", &idxs, &icnt) == CORM_OK) {
                corm_index_info_free(idxs, icnt);
            }
        }
        (void)corm_exec(db, "SELECT COUNT(*) FROM mt_t");
    }
    return NULL;
}

static void
test_backend_ops_locking_mt(void)
{
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE mt_t (id INTEGER PRIMARY KEY, name TEXT)") == CORM_OK);
    assert(corm_exec(db, "CREATE INDEX idx_mt_name ON mt_t(name)") == CORM_OK);

    pthread_t th[4];
    for (int i = 0; i < 4; i++) {
        assert(pthread_create(&th[i], NULL, mt_ops_worker, db) == 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
    }
    corm_close(db);
    printf("test_backend_ops_locking_mt PASSED\n");
}

int
main(void)
{
    test_logger_interceptor();
    test_crud_logger_and_error_recording();
    test_backend_ops_locking_mt();
    return 0;
}
