# CORM 项目代码完善度改进任务计划（0.2.0 版本）

## 1. 概述

本计划针对 **已实现功能** 的代码完善度问题进行改进，**不考虑新增功能**。问题来源于对 CORM 项目 0.2.0 版本源代码的完整审查，结合本次会话已完成的 P0/P1/P2 阶段修复，剩余问题分为三个优先级阶段：

- **P0（高优先级）**：影响正确性，可能导致编译错误、资源泄漏或未定义行为，必须优先修复。
- **P1（中优先级）**：影响可维护性，代码重复、错误上下文不一致、长函数，应在 P0 完成后处理。
- **P2（低优先级）**：影响性能边缘情况或代码规范细节，可在 P1 完成后根据实际需求选择性处理。

---

## 2. 已完成任务（供参考，无需重复）

### P0 阶段：正确性修复（已全部完成）

| 任务 | 说明 | 提交 |
|------|------|------|
| 清理 `corm_internal.h` 重复声明 | 删除了 4 个函数各重复 3 次的声明（共 12 行） | `5364985` |
| `corm_open_with_config` 引入 `goto cleanup` | 统一错误路径资源释放，跟踪 `lock_init/reg_init/cache_created` 标志 | `6a41a88` |
| `corm_stmt_cache_create` / `corm_pool_create` 引入 `goto cleanup` | 统一初始化错误路径，确保所有资源释放 | `6a41a88` |
| ASan 泄漏修复：`test_upsert.c` | 6 个栈分配查询添加 `last_build_sql` init/free | `ce42f66` |
| ASan 泄漏修复：`test_query.c` | 8 个栈分配查询添加 `last_build_sql` init/free | `a900c30` |
| ASan 泄漏修复：`arena_query.c` | `corm_arena_query_new/free/reset` 管理 `last_build_sql` | `bba0fb9` |
| ASan 泄漏修复：`async.c` | `corm_future_free` 释放 `query_copy->last_build_sql` | `20e14d4` |

### P1 阶段：可维护性改进（已全部完成）

| 任务 | 说明 | 提交 |
|------|------|------|
| `corm_locked_*` 单参数宏重构 | 添加 `CORM_LOCKED_ERR_FUNC1` / `CORM_LOCKED_VAL_FUNC1`，覆盖 ping/last_id/affected/begin/commit/rollback | `e20b74e` |
| 拆分 `sqlite_bind_params` | 提取 `sqlite_bind_value()` 单参数绑定辅助函数 | `5ec4349` |
| 拆分 `corm_build_sql` | 提取 `build_select/insert/update/delete_sql()` 四个辅助函数 | `5ec4349` |
| 拆分 `create_table` | 提取 `build_column_def()` 单列定义构建辅助函数 | `5ec4349` |
| 拆分 `corm_delete_internal` | 提取 `apply_soft_delete()` 和 `finalize_write_op()` | `78dcaf7` |
| 连接池 O(1) untrack | 双向链表 + `db->pool_node` 指针，O(N) → O(1) | `36a85f3` |
| `_dt_cache` 哈希化 | 32 桶哈希表，datetime 字符串查找 O(N) → O(1) | `3296848` |
| 查询构建器错误上下文 | 新增 `last_build_sql` 字段，构建失败时附加到错误上下文 | `b7bdff1` |
| 缓存层错误上下文 | `corm_cache_on_table_write()` / `corm_cache_query_get()` 附加表名 | `31144bf` |
| 结果集引用计数文档化 | `result.h` + `AGENTS.md` 文档化 retain/release 所有权规则 | `36edabb` |
| 实验性头文件标记 | 5 个头文件添加 `@experimental` 标记 | `4e253d2` |
| 构建时格式检查 | 添加 `CORM_ENFORCE_FORMAT_ON_BUILD` CMake 选项 | `0d79dd5` |
| AGENTS.md / IMPROVEMENT_PLAN.md | 项目规范和任务计划文档 | `e95ce83` / `ec8bad3` |

### P2 阶段：性能优化（部分完成）

| 任务 | 说明 | 提交 |
|------|------|------|
| 异步查询取消/超时 | 新增 `corm_future_wait_timeout()` / `corm_future_cancel()`，`CORM_ERR_ABORTED` (0x602) | `8a5df5b` |
| 连接池健康检查优化 | 根据空闲连接数动态调整检查间隔（50ms–30000ms） | `f0227f6` |

---

## 3. 剩余任务（需执行）

### P1 阶段：剩余可维护性改进

#### P1-1：多参数 `corm_locked_*` 包装函数替代方案确认

**问题描述**：  
`src/corm.c` 中 `corm_locked_exec`、`corm_locked_exec2`、`corm_locked_query`、`corm_locked_find_query`、`corm_locked_insert_record`、`corm_locked_insert_batch`、`corm_locked_update_query`、`corm_locked_delete_query`、`corm_locked_aggregate_query`、`corm_locked_ensure_model`、`corm_locked_escape_string`、`corm_locked_describe_table`、`corm_locked_describe_indexes`、`corm_locked_advisory_lock`、`corm_locked_advisory_unlock`、`corm_locked_create_index`、`corm_locked_drop_index` 等 15 个包装函数结构高度重复，均为“检查 NULL → 加锁 → 调用 backend_real->fn → 解锁 → 返回”。目前宏仅覆盖单参数 `corm_err_t` 返回和单参数值返回的情况，多参数函数因 C 预处理器无法正确处理带类型声明的逗号分隔参数列表（`const char* sql, ...` 中的逗号被宏拆分），宏方案不可行。

**涉及文件**：
- `src/corm.c`

**可行方案**：
由于 C 预处理器限制，无法用通用宏覆盖多参数函数。替代方案：
1. 保持现有手动包装函数，但统一代码风格（已通过 clang-format 检查）。
2. 或考虑为每类参数签名定义专用宏（如 `CORM_LOCKED_ERR_FUNC2` 接受两个额外参数，`CORM_LOCKED_ERR_FUNC3` 接受三个，等），但这会增加宏定义数量，收益有限。

**验收标准**：
- 多参数包装函数代码风格统一，通过 `clang-format --dry-run -Werror`
- `make -j$(nproc)` 无编译错误或警告
- 28 个 CTest 全部通过

**预估工时**：0.5 小时（确认无更优方案后保持现状，仅规范风格）

**依赖**：无

---

#### P1-2：查询构建器执行阶段错误上下文增强

**问题描述**：  
`src/builder.c` 中 `corm_build_sql()` 已通过 `last_build_sql` 字段记录构建成功的 SQL，但查询执行阶段（`src/query_exec.c` 中的 `query_exec()`、后端驱动 `exec`/`query` 等）在执行失败时，错误信息仍缺少构建阶段的 SQL 上下文。当查询执行失败时，开发者难以定位是哪条 SQL 导致了问题。

**涉及文件**：
- `src/query.c`（`corm_query_t` 结构体）
- `src/builder.c`（`corm_build_sql()`）
- `src/query_exec.c`（`query_exec()`、执行入口）
- `src/backend/sqlite3.c`、`src/backend/mysql.c`、`src/backend/postgres.c`（后端执行入口）
- `src/internal/corm_internal.h`（如需新增字段）

**可行方案**：
1. 在 `corm_query_t` 中新增 `last_exec_sql` 字段（`corm_strbuf_t`），在查询执行前保存即将执行的 SQL。
2. 在查询执行入口（`query_exec()` 或后端 `exec`/`query`）中，若执行失败，将 `last_exec_sql` 的内容附加到错误上下文中。
3. 确保 `corm_query_free()` 和 `corm_query_reset()` 正确释放 `last_exec_sql`。

**验收标准**：
- 查询执行前，`q->last_exec_sql` 包含完整的待执行 SQL
- 查询执行失败时，错误信息可关联到执行的 SQL
- `corm_query_free()` / `corm_query_reset()` 正确释放 `last_exec_sql`，无内存泄漏
- `make -j$(nproc)` 无错误，28 个 CTest 全部通过
- ASan 构建无内存泄漏报告

**预估工时**：2 小时

**依赖**：P1-1（确认多参数宏无更优方案后）

---

#### P1-3：错误处理一致性 — 缓存层和后端驱动错误上下文

**问题描述**：  
核心层错误处理使用 `corm_error_t` 带 SQL/backend/os_errno 字段，但缓存层和后端驱动的错误上下文不一致。缓存层虽已部分附加表名，但后端驱动（SQLite/MySQL/PostgreSQL）的错误返回缺少 SQL 上下文，导致上层调用者难以定位问题来源。

**涉及文件**：
- `src/backend/sqlite3.c`
- `src/backend/mysql.c`
- `src/backend/postgres.c`
- `src/cache/cache.c`
- `src/internal/corm_internal.h`

**可行方案**：
1. 审查后端驱动的所有错误返回路径，确保关键错误携带 SQL 上下文（如执行的 SQL 片段）。
2. 在 `corm_error_t` 中已有 `sql` 字段，确保后端驱动执行失败时能将 SQL 传递到该字段。
3. 缓存层已部分完成，检查是否有遗漏的错误路径。

**验收标准**：
- 后端驱动的主要错误路径均携带 SQL 上下文信息
- 缓存层的主要错误路径均携带表名/查询键上下文
- `make -j$(nproc)` 无错误，28 个 CTest 全部通过

**预估工时**：2 小时

**依赖**：P1-2

---

#### P1-4：内存所有权文档化 — 预处理语句缓存使用规范

**问题描述**：  
`corm_stmt_cache_t` 的预处理语句缓存机制在文档中未明确说明所有权转移规则，容易导致误用（如重复释放、悬空指针）。

**涉及文件**：
- `src/internal/stmt_cache.h`
- `src/internal/stmt_cache.c`
- `AGENTS.md`

**可行方案**：
1. 在 `stmt_cache.h` 中为 `corm_stmt_cache_put`、`corm_stmt_cache_get`、`corm_stmt_cache_remove` 添加明确的所有权说明。
2. 在 `AGENTS.md` 中增加“预处理语句缓存所有权”小节，说明缓存条目的生命周期管理。
3. 在 `corm_stmt_cache_put` 等函数注释中说明 stmt 所有权归缓存，调用者不应自行释放。

**验收标准**：
- `stmt_cache.h` 中所有缓存相关函数均有明确的所有权说明
- `AGENTS.md` 包含预处理语句缓存所有权章节
- 无代码逻辑变更，28 个 CTest 全部通过

**预估工时**：1 小时

**依赖**：无

---

### P2 阶段：剩余性能优化

#### P2-1：异步查询取消机制的后端驱动中断支持

**问题描述**：  
`src/async.c` 中已添加 `canceled` 标志和 `corm_future_cancel()` 接口，但 worker 线程仅在执行前检查标志。对于已在执行中的查询，缺乏后端驱动级别的中断机制（如 SQLite `sqlite3_interrupt()`、PostgreSQL `statement_timeout`），长时间运行的查询无法被及时中断。

**涉及文件**：
- `src/async.c`
- `src/backend/sqlite3.c`
- `src/backend/postgres.c`
- `src/backend/mysql.c`
- `include/corm/future.h`

**可行方案**：
1. 为后端驱动添加查询中断钩子（如 `backend_interrupt` 函数指针）。
2. 在 `corm_future_cancel()` 设置取消标志后，若查询正在执行，调用后端中断钩子。
3. SQLite 实现 `sqlite3_interrupt()`，PostgreSQL 使用 `PQcancel`，MySQL 使用 `mysql_kill` 或断开连接。

**验收标准**：
- 后端驱动中断接口已定义并实现（至少 SQLite）
- `corm_future_cancel()` 在查询执行中调用时，能触发后端中断
- `make -j$(nproc)` 无错误，28 个 CTest 全部通过

**预估工时**：3 小时

**依赖**：P2-1（已完成的异步取消基础）

---

#### P2-2：连接池健康检查线程优化（已完成，无需重复）

**状态**：已在提交 `f0227f6` 中完成，无需再执行。

---

#### P2-3：MongoDB 驱动 stub 完善（可选）

**问题描述**：  
`src/backend/mongodb.c` 目前为 stub 实现，无实际查询执行逻辑。如果项目需要 MongoDB 支持，需实现完整驱动。

**涉及文件**：
- `src/backend/mongodb.c`
- `include/corm/backend.h`

**可行方案**：
1. 实现 MongoDB 驱动的 `open`/`close`/`ping`/`exec`/`query` 等 vtable 函数。
2. 集成 `libmongoc` 客户端库。
3. 实现文档查询、插入、更新、删除等操作。

**验收标准**：
- MongoDB 驱动可编译并通过基本连接测试
- `make -j$(nproc)` 无错误

**预估工时**：8 小时+

**依赖**：需要 `libmongoc` 开发库

**备注**：此项为可选，取决于项目是否需要 MongoDB 生产支持。

---

## 4. 实施顺序建议

```
第 1 周：P1 阶段核心任务
  ├── P1-1：确认多参数 locked_* 宏无更优方案，保持现状并规范风格
  ├── P1-2：查询构建器执行阶段错误上下文（last_exec_sql 字段）
  └── P1-3：错误处理一致性 — 后端驱动和缓存层错误上下文
  → 提交并验证 CI 通过

第 2 周：P1 阶段文档任务
  └── P1-4：预处理语句缓存所有权文档化
  → 提交并验证 CI 通过

第 3 周：P2 阶段性能任务（根据实际需求决定是否执行）
  ├── P2-1：异步查询取消机制的后端驱动中断支持
  └── P2-3：MongoDB 驱动完善（可选）
  → 提交并验证 CI 通过
```

---

## 5. 验收检查清单（每项任务完成后）

- [ ] `cmake -B build -DCMAKE_BUILD_TYPE=Release -DCORM_BUILD_TESTS=ON -DCORM_ENFORCE_FORMAT_ON_BUILD=ON` 配置成功
- [ ] `cmake --build build --parallel $(nproc)` 无编译错误和警告
- [ ] `clang-format --dry-run -Werror` 对所有修改文件通过
- [ ] `cd build && ctest --output-on-failure` 28/28 全部通过
- [ ] 如启用 ASan：`cmake -B build-asan -DCORM_ENABLE_ASAN=ON` 构建并运行测试，无内存泄漏
- [ ] `git commit` 提交信息符合 conventional commit 规范（`fix:`/`refactor:`/`perf:`/`docs:`/`feat:`）
- [ ] `git push origin master` 推送成功
- [ ] GitHub CI 全部通过（build-and-test + format check + clang-tidy）

---

## 6. 文档同步要求

每项任务完成后，如涉及公共 API 变更或构建选项变更，须同步更新：
- `AGENTS.md`
- `README.md`（如涉及用户可见行为）
- `docs/` 下相关文档（如 `ARCHITECTURE.md`）
- `CHANGELOG.md`（如涉及用户可见行为变更）

---

## 7. 风险提示

| 风险 | 等级 | 缓解措施 |
|------|------|----------|
| 多参数 macro 受 C 预处理器限制 | 中 | 确认无更优方案后保持手动包装函数，仅规范代码风格 |
| 查询构建器执行上下文变更导致行为差异 | 低 | 新增字段不修改现有返回值，仅在错误路径附加上下文 |
| 后端驱动错误上下文变更 | 低 | 仅在错误路径附加 SQL，不影响正常执行路径 |
| 异步查询取消机制复杂度 | 中 | 先实现 wait_timeout，cancel 标志仅在执行前检查，不中断已执行查询；中断支持需谨慎实现，避免后端连接状态损坏 |
| MongoDB 驱动需要外部依赖 | 低 | 标记为可选，仅在有 `libmongoc` 时构建 |

---

## 8. 预计总工时

| 阶段 | 任务数 | 预估工时 |
|------|--------|----------|
| P1 | 4 项 | ~5.5 小时 |
| P2 | 2 项（含 1 项可选） | ~11+ 小时 |
| **合计** | **6 项** | **~16.5+ 小时** |

---

## 9. 已发布版本

| 版本 | 说明 | 提交 | Tag |
|------|------|------|-----|
| 0.1.0 | 初始发布 | - | - |
| 0.2.0 | 错误处理完善、代码重构、性能优化 | `6386822` | `v0.2.0` |

---