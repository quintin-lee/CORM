# CORM 稳定性与 API 加固实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 修复代码分析中确认的生命周期、引用计数、异步取消、查询 API 与模型校验风险，并消除文档漂移。

**Architecture:** 以最小 API 变更为原则：`corm_close` 保持原签名并增加尽力而为的重入保护，新增 `corm_close_ptr()` 作为可安全置空指针的关闭入口；结果集新增字符串拷贝 API；异步取消新增后端能力查询；查询构建新增参数化 `where` 便捷函数；模型注册增加表名长度上限。所有行为变更先写失败测试，再实现，最后跑完整 CTest 与格式检查。

**Tech Stack:** C11、CMake、CTest、SQLite3 内存库、clang-format 19。

---

## 范围说明

本计划覆盖分析报告中的 P0/P1 与可直接落地的 P2：

- `corm_close` 重入保护与安全关闭入口
- 结果集字符串悬空风险与引用计数下溢防护
- 后端中断能力查询与文档
- `corm_query_where_params()` 便捷 API
- 表名长度上限，避免缓存键静默失效
- 连接级分配器设置加锁与“暂未生效”标注
- ABI / 测试数量 / 连接池语义 / 取消能力文档修正

**不在本计划范围**（另立计划执行）：

- `expr_render`、`corm_cache_result_encode`、`json_find_key` 等复杂度拆分
- `sqlite3.c`、`postgres.c` 等大文件拆分
- MySQL 真正可中断查询的实现（需要额外连接/KILL QUERY 权限）
- MySQL/PostgreSQL/MongoDB/Oracle 真实集成测试与长时间 soak

---

## 文件结构

**修改：**

- `include/corm/corm.h` — `corm_close` 文档、`corm_close_ptr`、中断能力查询声明
- `include/corm/result.h` — `corm_result_string_dup` 声明
- `include/corm/query.h` — `corm_query_where_params` 声明
- `include/corm/types.h` — 表名长度上限常量
- `src/core/corm.c` — 关闭守卫、`corm_close_ptr`、能力查询、分配器加锁
- `src/core/result.c` — 引用计数守卫、字符串拷贝
- `src/query/query.c` — `corm_query_where_params` 实现
- `src/model/model.c` — 表名校验
- `include/corm/config.h` — `max_idle_conns` 语义注释
- `tests/test_core.c` — 关闭、结果集、能力查询、连接分配器测试
- `tests/test_query.c` — `where_params` 测试
- `tests/test_model.c` — 表名长度测试
- `docs/ARCHITECTURE.md`、`docs/THREAD_SAFETY.md`、`README.md` — 文档修正

**不新增源文件**，避免改变构建目标与测试注册结构。

---

## Task 0: 建立基线

**Files:** 无

- [ ] **Step 1: 配置 Debug 构建**

Run:
```bash
cmake -B build -DCMAKE_BUILD_TYPE=Debug -DCORM_BUILD_TESTS=ON
```

Expected: 配置成功，输出包含 `Build type: Debug`。

- [ ] **Step 2: 编译全部目标**

Run:
```bash
cmake --build build --parallel "$(nproc)"
```

Expected: 编译成功，无 warning-as-error。

- [ ] **Step 3: 运行基线测试**

Run:
```bash
cd build && ctest --output-on-failure
```

Expected: `100% tests passed, 0 tests failed out of 29`。

- [ ] **Step 4: 运行布局检查**

Run:
```bash
python3 scripts/check_style_layout.py
```

Expected: `PASSED`。

---

## Task 1: `corm_close` 重入保护与 `corm_close_ptr`

**Files:**

- Modify: `include/corm/corm.h:41`
- Modify: `include/corm/corm.h:296-306`（RAII 清理函数）
- Modify: `src/core/corm.c:691-731`
- Test: `tests/test_core.c`（新增函数并注册到 `main`）

**设计说明：** 在保持 `corm_close(corm_t*)` ABI 不变的前提下，无法让“释放后再次传入同一指针”变成安全操作。本任务做到两点：

1. 对仍在关闭流程中的句柄返回 `CORM_ERR_CLOSED`，避免两个线程同时进入销毁路径；
2. 新增 `corm_close_ptr(corm_t**)`，成功后把调用方指针置 NULL，使同一指针的重复关闭变成安全的空操作。

- [ ] **Step 1: 写失败测试**

在 `tests/test_core.c` 的 `test_custom_allocator_backend()` 之后加入：

```c
static void
test_close_ptr_idempotent(void)
{
    TEST("corm_close_ptr closes once and nulls the pointer");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(db != NULL);

    assert(corm_close_ptr(&db) == CORM_OK);
    assert(db == NULL);

    /* 已为 NULL 时重复调用必须是安全的空操作 */
    assert(corm_close_ptr(&db) == CORM_OK);
    assert(db == NULL);

    /* NULL 指针参数同样安全 */
    assert(corm_close_ptr(NULL) == CORM_OK);
    PASS();
}
```

在 `main()` 的 `test_custom_allocator_backend();` 之后加入：

```c
    test_close_ptr_idempotent();
```

- [ ] **Step 2: 运行测试确认失败**

Run:
```bash
cmake --build build --target test_core --parallel "$(nproc)"
```

Expected: 编译失败，报错包含 `implicit declaration of function 'corm_close_ptr'`。

- [ ] **Step 3: 声明并实现 `corm_close_ptr`**

在 `include/corm/corm.h:41` 替换：

```c
/** Close a database connection and free all resources.
 *  The handle becomes invalid after this call: call it exactly once.
 *  Concurrent or repeated calls on the same non-NULL handle are undefined
 *  behavior. Use corm_close_ptr() when the pointer may be closed twice. */
extern corm_err_t corm_close(corm_t* db);

/** Close a database connection and set @p dbp to NULL on success.
 *  Passing NULL or a pointer to NULL is a safe no-op. */
extern corm_err_t corm_close_ptr(corm_t** dbp);
```

在 `src/core/corm.c` 的 `corm_close()` 函数之后加入：

```c
corm_err_t
corm_close_ptr(corm_t** dbp)
{
    if (!dbp || !*dbp) {
        return CORM_OK;
    }
    corm_err_t err = corm_close(*dbp);
    if (err == CORM_OK) {
        *dbp = NULL;
    }
    return err;
}
```

把 `include/corm/corm.h` 的 RAII 清理函数改为：

```c
static inline void
corm_auto_db_cleanup(corm_t** dbp)
{
    (void)corm_close_ptr(dbp);
}
```

- [ ] **Step 4: 在 `corm_close` 中加入重入守卫**

在 `src/core/corm.c` 中，把：

```c
    pthread_mutex_lock(&db->backend_lock);
    if (db->async_inflight > 0) {
```

改为：

```c
    pthread_mutex_lock(&db->backend_lock);
    if (db->closing) {
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_CLOSED;
    }
    if (db->async_inflight > 0) {
```

- [ ] **Step 5: 运行测试确认通过**

Run:
```bash
cmake --build build --target test_core --parallel "$(nproc)"
./build/test_core
```

Expected: 输出包含 `PASS`，最后为 `0 failed`。

- [ ] **Step 6: 格式化并提交**

Run:
```bash
clang-format-19 -i include/corm/corm.h src/core/corm.c tests/test_core.c
clang-format-19 --dry-run -Werror include/corm/corm.h src/core/corm.c tests/test_core.c
git add include/corm/corm.h src/core/corm.c tests/test_core.c
git commit -m "fix: harden connection close with close_ptr and reentry guard"
```

---

## Task 2: 结果集字符串拷贝与引用计数守卫

**Files:**

- Modify: `include/corm/result.h:75`
- Modify: `src/core/result.c:134-146`
- Test: `tests/test_core.c`

**设计说明：** `corm_result_string()` 返回 result 内部指针，调用方在 `release` 后继续使用会悬空。新增 `corm_result_string_dup()` 返回调用方拥有的副本。引用计数守卫只能降低并发下溢概率，无法让“已释放后再 release”变成合法操作。

- [ ] **Step 1: 写失败测试**

在 `tests/test_core.c` 的 `test_close_ptr_idempotent()` 之后加入：

```c
static void
test_result_string_dup(void)
{
    TEST("corm_result_string_dup survives result release");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT 'hello' AS v", &r) == CORM_OK);
    assert(r != NULL);

    char* copy = corm_result_string_dup(r, 0, 0);
    assert(copy != NULL);
    assert(strcmp(copy, "hello") == 0);

    /* 越界访问返回 NULL */
    assert(corm_result_string_dup(r, 9, 9) == NULL);

    corm_result_release(r);

    /* 原 result 已释放，副本仍然有效 */
    assert(strcmp(copy, "hello") == 0);
    corm_free(copy);
    corm_close(db);
    PASS();
}
```

在 `main()` 中加入：

```c
    test_result_string_dup();
```

- [ ] **Step 2: 运行测试确认失败**

Run:
```bash
cmake --build build --target test_core --parallel "$(nproc)"
```

Expected: 编译失败，报错包含 `implicit declaration of function 'corm_result_string_dup'`。

- [ ] **Step 3: 实现字符串拷贝**

在 `include/corm/result.h:75` 的 `corm_result_string` 声明之后加入：

```c
/** Return a newly allocated copy of the string value at (row, col).
 *  The caller owns the returned buffer and MUST release it with corm_free().
 *  Returns NULL when the cell is out of range, NULL, or not a string type. */
extern char* corm_result_string_dup(corm_result_t* r, int row, int col);
```

在 `src/core/result.c` 的 `corm_result_string()` 函数之后加入：

```c
char*
corm_result_string_dup(corm_result_t* r, int row, int col)
{
    const char* s = corm_result_string(r, row, col);
    if (!s) {
        return NULL;
    }
    size_t len = strlen(s) + 1;
    char*  out = (char*)corm_malloc(len);
    if (out) {
        memcpy(out, s, len);
    }
    return out;
}
```

- [ ] **Step 4: 加入引用计数守卫**

在 `src/core/result.c` 的 `corm_result_release()` 中，把：

```c
    pthread_mutex_lock(&r->refcount_lock);
    r->refcount--;
```

改为：

```c
    pthread_mutex_lock(&r->refcount_lock);
    if (r->refcount <= 0) {
        /* Defensive: a concurrent double release must not underflow and free
         * the same result twice. Sequential release-after-free is still UB. */
        pthread_mutex_unlock(&r->refcount_lock);
        return;
    }
    r->refcount--;
```

- [ ] **Step 5: 运行测试确认通过**

Run:
```bash
cmake --build build --target test_core --parallel "$(nproc)"
./build/test_core
```

Expected: 测试通过，`0 failed`。

- [ ] **Step 6: 格式化并提交**

Run:
```bash
clang-format-19 -i include/corm/result.h src/core/result.c tests/test_core.c
clang-format-19 --dry-run -Werror include/corm/result.h src/core/result.c tests/test_core.c
git add include/corm/result.h src/core/result.c tests/test_core.c
git commit -m "fix: add result string copy and refcount underflow guard"
```

---

## Task 3: 后端中断能力查询

**Files:**

- Modify: `include/corm/corm.h`（`corm_ping` 声明之后）
- Modify: `src/core/corm.c`（`corm_ping` 实现之后）
- Modify: `docs/THREAD_SAFETY.md`
- Test: `tests/test_core.c`

**设计说明：** 不同后端的 `interrupt` 支持不一致。新增只读能力查询，调用方可据此决定取消语义，不改变现有 `corm_future_cancel()` 行为。

- [ ] **Step 1: 写失败测试**

在 `tests/test_core.c` 加入：

```c
static void
test_backend_interrupt_capability(void)
{
    TEST("backend interrupt capability is queryable");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_backend_supports_interrupt(db) == true);
    corm_close(db);

    assert(corm_backend_supports_interrupt(NULL) == false);
    PASS();
}
```

在 `main()` 中加入：

```c
    test_backend_interrupt_capability();
```

- [ ] **Step 2: 运行测试确认失败**

Run:
```bash
cmake --build build --target test_core --parallel "$(nproc)"
```

Expected: 编译失败，报错包含 `implicit declaration of function 'corm_backend_supports_interrupt'`。

- [ ] **Step 3: 声明并实现能力查询**

在 `include/corm/corm.h` 的 `corm_ping` 声明之后加入：

```c
/** Return true when the connection's backend implements interrupt().
 *  When false, corm_future_cancel() only marks the future canceled and
 *  cannot abort an already executing query. */
extern bool corm_backend_supports_interrupt(corm_t* db);
```

在 `src/core/corm.c` 的 `corm_ping()` 函数之后加入：

```c
bool
corm_backend_supports_interrupt(corm_t* db)
{
    return db != NULL && db->backend != NULL && db->backend->interrupt != NULL;
}
```

- [ ] **Step 4: 补充文档**

在 `docs/THREAD_SAFETY.md` 的异步章节末尾加入：

```markdown
### Backend cancellation capability

`corm_backend_supports_interrupt(db)` reports whether `corm_future_cancel()`
can abort an executing query:

| Backend   | Interrupt support | Notes |
|-----------|-------------------|-------|
| SQLite3   | Yes               | `sqlite3_interrupt()` |
| PostgreSQL| Yes               | `PQcancel()` |
| Oracle    | Yes               | `dpiConn_breakExecution()` |
| MySQL     | No                | Cancel only marks the future; the running statement completes |
| MongoDB   | No                | Cancel only marks the future |
```

- [ ] **Step 5: 运行测试确认通过**

Run:
```bash
cmake --build build --target test_core --parallel "$(nproc)"
./build/test_core
```

Expected: `0 failed`。

- [ ] **Step 6: 格式化并提交**

Run:
```bash
clang-format-19 -i include/corm/corm.h src/core/corm.c tests/test_core.c
clang-format-19 --dry-run -Werror include/corm/corm.h src/core/corm.c tests/test_core.c
git add include/corm/corm.h src/core/corm.c tests/test_core.c docs/THREAD_SAFETY.md
git commit -m "feat: expose backend query interrupt capability"
```

---

## Task 4: `corm_query_where_params()` 便捷 API

**Files:**

- Modify: `include/corm/query.h:105-107`
- Modify: `src/query/query.c:359-373`
- Test: `tests/test_query.c`

**设计说明：** 现有 `corm_query_where()` 只拼接 SQL，值必须再调用 `corm_query_bind()`。新增一次性完成“追加条件 + 绑定参数”的 API，降低占位符与参数错配概率。

- [ ] **Step 1: 写失败测试**

在 `tests/test_query.c` 文件顶部（现有 `test_*_t` 定义之后）加入：

```c
typedef struct {
    int id;
} where_params_row_t;

static corm_field_t where_params_fields[] = {
    {.name = "id",
     .type = CORM_INT,
     .offset = offsetof(where_params_row_t, id),
     .size = sizeof(int)},
};

static corm_model_t where_params_model = {
    .table_name = "where_params",
    .struct_size = sizeof(where_params_row_t),
    .fields = where_params_fields,
    .field_count = 1,
};
```

在 `main()` 之前加入测试函数：

```c
static void
test_where_params(void)
{
    TEST("corm_query_where_params appends and binds values");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_query_t* q = corm_query_new(db, &where_params_model);
    assert(q != NULL);

    corm_value_t vals[2] = {
        {.type = CORM_INT, .is_null = false, .v.i = 18},
        {.type = CORM_STRING, .is_null = false, .v.s = "alice"},
    };
    assert(corm_query_where_params(q, "age > ? AND name = ?", vals, 2) == q);
    assert(q->param_count == 2);
    assert(q->params[0].v.i == 18);
    assert(strcmp(q->params[1].v.s, "alice") == 0);
    assert(q->params[1].v.s != vals[1].v.s); /* 深拷贝 */
    assert(strcmp(corm_strbuf_cstr(&q->where), "age > ? AND name = ?") == 0);

    corm_query_free(q);

    corm_query_t* bad = corm_query_new(db, &where_params_model);
    assert(bad != NULL);
    assert(corm_query_where_params(bad, "id = ?", NULL, 1) == bad);
    assert(bad->build_err == CORM_ERR_BOUNDS);
    corm_query_free(bad);

    corm_close(db);
    PASS();
}
```

在 `main()` 中加入：

```c
    test_where_params();
```

- [ ] **Step 2: 运行测试确认失败**

Run:
```bash
cmake --build build --target test_query --parallel "$(nproc)"
```

Expected: 编译失败，报错包含 `implicit declaration of function 'corm_query_where_params'`。

- [ ] **Step 3: 声明并实现 API**

在 `include/corm/query.h` 的 `corm_query_where` 声明之后加入：

```c
/** Append a WHERE condition and bind @p count values in order.
 *  Equivalent to corm_query_where(q, condition) followed by one
 *  corm_query_bind() call per parameter. Values are deep-copied. */
extern corm_query_t* corm_query_where_params(corm_query_t*       q,
                                             const char*         condition,
                                             const corm_value_t* params,
                                             int                 count);
```

在 `src/query/query.c` 的 `corm_query_where()` 之后加入：

```c
corm_query_t*
corm_query_where_params(corm_query_t*       q,
                        const char*         condition,
                        const corm_value_t* params,
                        int                 count)
{
    if (!q) {
        return NULL;
    }
    if (!condition) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (count < 0 || (count > 0 && !params)) {
        query_set_err(q, CORM_ERR_BOUNDS);
        return q;
    }
    if (q->where.len > 0 && !query_append_str(q, &q->where, " AND ")) {
        return q;
    }
    if (!query_append_str(q, &q->where, condition)) {
        return q;
    }
    for (int i = 0; i < count; i++) {
        corm_query_bind(q, params[i]);
        if (q->build_err != CORM_OK) {
            return q;
        }
    }
    return q;
}
```

- [ ] **Step 4: 运行测试确认通过**

Run:
```bash
cmake --build build --target test_query --parallel "$(nproc)"
./build/test_query
```

Expected: 输出包含 `test_where_params` 的 `PASS`，最后 `0 failed`。

- [ ] **Step 5: 格式化并提交**

Run:
```bash
clang-format-19 -i include/corm/query.h src/query/query.c tests/test_query.c
clang-format-19 --dry-run -Werror include/corm/query.h src/query/query.c tests/test_query.c
git add include/corm/query.h src/query/query.c tests/test_query.c
git commit -m "feat: add corm_query_where_params convenience API"
```

---

## Task 5: 表名长度上限

**Files:**

- Modify: `include/corm/types.h`（`CORM_ABI_VERSION` 附近）
- Modify: `src/model/model.c:203-213`
- Test: `tests/test_model.c`

**设计说明：** 缓存键缓冲区为 320 字节。prefix 最多 63、哈希 64、版本 31，剩余约 150 字节给表名。当前表名无长度限制，超长表名会让缓存键构建返回 `CORM_ERR_BOUNDS`，在 `fail_open=true` 下表现为“缓存永远不命中”。取 128 可保证 `63 + 3 + 128 + 2 + 31 + 1 + 64 + 1 = 293 < 320`。在模型注册阶段拒绝超长表名，使问题显式化。

- [ ] **Step 1: 写失败测试**

在 `tests/test_model.c` 的 `main()` 之前加入：

```c
static void
test_table_name_length_limit(void)
{
    TEST("model table names are bounded");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    typedef struct {
        int id;
    } long_name_row_t;

    corm_field_t field = {
        .name = "id",
        .type = CORM_INT,
        .offset = offsetof(long_name_row_t, id),
        .size = sizeof(int),
    };

    char name[CORM_MAX_TABLE_NAME_LEN + 2];
    memset(name, 'a', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';

    corm_model_t model = {
        .table_name = name,
        .struct_size = sizeof(long_name_row_t),
        .fields = &field,
        .field_count = 1,
    };

    assert(corm_register_model(db, &model) == CORM_ERR_BOUNDS);

    corm_close(db);
    PASS();
}
```

在 `main()` 中加入：

```c
    test_table_name_length_limit();
```

- [ ] **Step 2: 运行测试确认失败**

Run:
```bash
cmake --build build --target test_model --parallel "$(nproc)"
./build/test_model
```

Expected: `test_table_name_length_limit` 失败（当前返回 `CORM_OK`）。

- [ ] **Step 3: 定义上限并校验**

在 `include/corm/types.h` 的 `CORM_ABI_VERSION` 定义之后加入：

```c
/** Maximum supported table-name length in bytes, excluding the NUL terminator.
 *  Keeps cache keys (prefix:q:<table>:v<ver>:<hash>) within their fixed buffer. */
#define CORM_MAX_TABLE_NAME_LEN 128
```

在 `src/model/model.c` 的 `corm_validate_model()` 中，把：

```c
    if (!corm_is_simple_identifier(model->table_name)) {
        return CORM_ERR_TYPE;
    }
```

改为：

```c
    size_t table_len = strlen(model->table_name);
    if (table_len == 0 || table_len > CORM_MAX_TABLE_NAME_LEN) {
        return CORM_ERR_BOUNDS;
    }
    if (!corm_is_simple_identifier(model->table_name)) {
        return CORM_ERR_TYPE;
    }
```

- [ ] **Step 4: 运行测试确认通过**

Run:
```bash
cmake --build build --target test_model --parallel "$(nproc)"
./build/test_model
```

Expected: `0 failed`。

- [ ] **Step 5: 格式化并提交**

Run:
```bash
clang-format-19 -i include/corm/types.h src/model/model.c tests/test_model.c
clang-format-19 --dry-run -Werror include/corm/types.h src/model/model.c tests/test_model.c
git add include/corm/types.h src/model/model.c tests/test_model.c
git commit -m "fix: bound model table names to protect cache keys"
```

---

## Task 6: 连接级分配器 API 现状修正

**Files:**

- Modify: `include/corm/corm.h:216-223`
- Modify: `src/core/corm.c:1039-1055`
- Test: `tests/test_core.c`

**设计说明（重要）：** 代码核查确认 `db->malloc_fn/realloc_fn/free_fn/strdup_fn` 只有 `corm_set_connection_allocator()` 写入，**没有任何分配路径读取**，因此该 API 当前是静默 no-op。本任务不假装它已生效，而是：

1. 为设置操作加锁，消除并发写数据竞争；
2. 在公共头文件中明确标注该 API 为 reserved/暂未生效，引导用户使用 `corm_set_allocator()`；
3. 增加烟雾测试，保证设置后连接仍可正常使用；
4. 真正实现连接级分配器需要给结果集和后端分配路径传入 db 所有者，单独立项。

- [ ] **Step 1: 添加烟雾测试**

在 `tests/test_core.c` 的 `test_custom_allocator_backend()` 之后加入：

```c
static void
test_connection_allocator_api(void)
{
    TEST("per-connection allocator setter is safe and connection stays usable");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_set_connection_allocator(db, my_malloc, my_realloc, my_free, my_strdup);

    assert(corm_exec(db, "CREATE TABLE alloc_conn (id INTEGER)") == CORM_OK);

    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT 1 AS v", &r) == CORM_OK);
    assert(r != NULL);
    corm_result_release(r);

    corm_close(db);
    PASS();
}
```

在 `main()` 中加入：

```c
    test_connection_allocator_api();
```

- [ ] **Step 2: 运行测试，确认当前通过**

Run:
```bash
cmake --build build --target test_core --parallel "$(nproc)"
./build/test_core
```

Expected: PASS（测试只验证设置操作安全、连接可用，不声称回调已生效）。

- [ ] **Step 3: 更新公共文档**

把 `include/corm/corm.h` 中 `corm_set_connection_allocator` 的注释替换为：

```c
/** Set custom memory allocator hooks for a specific connection.
 *
 *  @note Reserved / currently not applied: this version stores the callbacks
 *  on the connection, but allocation paths still use the process-wide
 *  allocator configured by corm_set_allocator(). Do not rely on
 *  per-connection allocators yet.
 *
 *  Passing NULL for a callback falls back to the corresponding global hook.
 *  The callback fields are updated under backend_lock, so the call itself is
 *  thread-safe. Current allocation paths do not consult these fields. */
```

- [ ] **Step 4: 加锁**

把 `src/core/corm.c` 中的：

```c
    db->malloc_fn =
        malloc_fn ? malloc_fn : atomic_load_explicit(&g_malloc_fn, memory_order_acquire);
    db->realloc_fn =
        realloc_fn ? realloc_fn : atomic_load_explicit(&g_realloc_fn, memory_order_acquire);
    db->free_fn = free_fn ? free_fn : atomic_load_explicit(&g_free_fn, memory_order_acquire);
    db->strdup_fn =
        strdup_fn ? strdup_fn : atomic_load_explicit(&g_strdup_fn, memory_order_acquire);
```

改为：

```c
    pthread_mutex_lock(&db->backend_lock);
    db->malloc_fn =
        malloc_fn ? malloc_fn : atomic_load_explicit(&g_malloc_fn, memory_order_acquire);
    db->realloc_fn =
        realloc_fn ? realloc_fn : atomic_load_explicit(&g_realloc_fn, memory_order_acquire);
    db->free_fn = free_fn ? free_fn : atomic_load_explicit(&g_free_fn, memory_order_acquire);
    db->strdup_fn =
        strdup_fn ? strdup_fn : atomic_load_explicit(&g_strdup_fn, memory_order_acquire);
    pthread_mutex_unlock(&db->backend_lock);
```

- [ ] **Step 5: 运行测试确认通过**

Run:
```bash
cmake --build build --target test_core --parallel "$(nproc)"
./build/test_core
```

Expected: `0 failed`。

- [ ] **Step 6: TSAN 验证（可选但推荐）**

Run:
```bash
cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DCORM_BUILD_TESTS=ON -DCORM_ENABLE_TSAN=ON
cmake --build build-tsan --target test_core --parallel "$(nproc)"
./build-tsan/test_core
```

Expected: 无 `WARNING: ThreadSanitizer`。

- [ ] **Step 7: 格式化并提交**

Run:
```bash
clang-format-19 -i include/corm/corm.h src/core/corm.c tests/test_core.c
clang-format-19 --dry-run -Werror include/corm/corm.h src/core/corm.c tests/test_core.c
git add include/corm/corm.h src/core/corm.c tests/test_core.c
git commit -m "fix: synchronize and document per-connection allocator API"
```

---

## Task 7: 文档与语义修正

**Files:**

- Modify: `docs/ARCHITECTURE.md:68`、`docs/ARCHITECTURE.md:320`、`docs/ARCHITECTURE.md:469-475`
- Modify: `README.md:97`、`README.md:511`、`README.md:708`
- Modify: `include/corm/config.h:38`

- [ ] **Step 1: 修正 ABI 版本**

把 `docs/ARCHITECTURE.md` 中：

```markdown
- `CORM_ABI_VERSION 1` — version constant in `types.h`
```

改为：

```markdown
- `CORM_ABI_VERSION 2` — version constant in `include/corm/types.h`
```

同时把该节标题中的 `include/corm/corm.h` 改为 `include/corm/types.h`。

- [ ] **Step 2: 修正 CTest 数量**

把以下三处 `28 CTest suites` 改为 `29 CTest suites`：

- `README.md:97`：`28 CTest suites + live-DB integration test binaries`
- `README.md:708`：`28 CTest suites (plus 6 integration test binaries ...)`
- `docs/ARCHITECTURE.md:68`：`28 CTest suites + benchmarks & integration binaries`

- [ ] **Step 3: 明确 `max_idle_conns` 语义**

把 `include/corm/config.h:38` 改为：

```c
    int  max_idle_conns;       /**< Maximum idle connections in pool (default: 2;
                                    0 = unlimited) */
```

把 `README.md:511` 的示例同步改为：

```c
    int max_idle_conns;        /* Max idle connections (default: 2; 0 = unlimited) */
```

在 `docs/ARCHITECTURE.md:320` 的 idle 管理说明后追加：

```markdown
  A value of `0` means "unlimited idle connections"; use a positive value to cap
  the number of connections kept open after release.
```

- [ ] **Step 4: 验证文档一致性**

Run:
```bash
grep -q 'CORM_ABI_VERSION 2' docs/ARCHITECTURE.md
grep -q '29 CTest suites' README.md
grep -q '29 CTest suites' docs/ARCHITECTURE.md
grep -q '0 = unlimited' include/corm/config.h
grep -q '0 = unlimited' README.md
! grep -q 'CORM_ABI_VERSION 1' docs/ARCHITECTURE.md
! grep -q '28 CTest suites' README.md
! grep -q '28 CTest suites' docs/ARCHITECTURE.md
```

Expected: 所有命令退出码为 0。

- [ ] **Step 5: 提交**

Run:
```bash
git add docs/ARCHITECTURE.md docs/THREAD_SAFETY.md README.md include/corm/config.h
git commit -m "docs: fix ABI version, test count, pool and cancellation semantics"
```

---

## Task 8: 全量回归与格式门禁

**Files:** 无

- [ ] **Step 1: 编译全部目标**

Run:
```bash
cmake --build build --parallel "$(nproc)"
```

Expected: 构建成功。

- [ ] **Step 2: 运行全部测试**

Run:
```bash
cd build && ctest --output-on-failure
```

Expected: `100% tests passed, 0 tests failed out of 29`。

- [ ] **Step 3: 运行布局检查**

Run:
```bash
python3 scripts/check_style_layout.py
```

Expected: `PASSED`。

- [ ] **Step 4: 运行格式检查**

Run:
```bash
clang-format-19 --dry-run -Werror \
  include/corm/corm.h include/corm/result.h include/corm/query.h include/corm/types.h \
  src/core/corm.c src/core/result.c src/query/query.c src/model/model.c \
  tests/test_core.c tests/test_query.c tests/test_model.c
```

Expected: 无输出、退出码 0。

- [ ] **Step 5: 创建汇总提交（如前面已分任务提交，可跳过）**

Run:
```bash
git status --short
```

Expected: 工作区干净；若不是，按任务拆分补提交。

---

## 验收标准

1. `ctest` 29/29 通过，新增测试全部包含在套件内。
2. `clang-format-19 --dry-run -Werror` 对所有改动文件通过。
3. `python3 scripts/check_style_layout.py` 通过。
4. `corm_close_ptr(NULL)` 与重复调用均为安全空操作。
5. `corm_result_string_dup()` 返回的副本在 result 释放后仍可读。
6. `corm_backend_supports_interrupt()` 对 SQLite 返回 true，对 NULL 返回 false。
7. `corm_query_where_params()` 正确追加条件、深拷贝参数，并对 NULL 参数设置粘性构建错误。
8. 超过 128 字节的表名在 `corm_register_model()` 阶段返回 `CORM_ERR_BOUNDS`。
9. ABI 版本文档为 2，README 与 ARCHITECTURE 测试数量为 29，`max_idle_conns` 语义明确。
10. `corm_set_connection_allocator()` 已加锁，并在公共头文件中明确标注为 reserved/暂未生效。

---

## 后续独立计划

以下工作风险或范围较大，建议单独立项：

1. **复杂度拆分**：`expr_render`、`corm_cache_result_encode`、`json_find_key`、`corm_sanitize_sql`。
2. **大文件拆分**：`sqlite3.c`（已达 1200 行硬上限）、`postgres.c`、`corm.c`。
3. **MySQL 真正中断**：评估 `KILL QUERY`、额外管理连接与权限模型。
4. **多后端集成验证**：MySQL/PostgreSQL/MongoDB/Oracle 真实服务 + ASan/UBSan/TSan + fuzzer 长跑。
5. **缓存键长期方案**：用表名哈希替代明文表名，彻底移除固定缓冲区长度约束。
