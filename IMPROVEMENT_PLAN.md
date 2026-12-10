# CORM 项目代码完善度改进任务计划（更新版）

## 1. 概述

本计划针对 **已实现功能** 的代码完善度问题进行改进，**不考虑新增功能**。问题来源于对 CORM 项目源代码的完整审查，结合本次会话已完成的 P0/P1/P2 阶段修复，剩余问题分为三个优先级阶段：

- **P0（高优先级）**：影响正确性，可能导致编译错误、资源泄漏或未定义行为，必须优先修复。
- **P1（中优先级）**：影响可维护性，代码重复、错误上下文不一致、长函数，应在 P0 完成后处理。
- **P2（低优先级）**：影响性能边缘情况或代码规范细节，可在 P1 完成后根据实际需求选择性处理。

---

## 2. 已完成任务（本次会话已完成，供参考）

| 阶段 | 任务 | 说明 | 提交 |
|------|------|------|------|
| P0 | 清理 `corm_internal.h` 重复声明 | 删除了 4 个函数各重复 3 次的声明 | `5364985` |
| P0 | `corm_open_with_config` 引入 `goto cleanup` | 统一错误路径资源释放 | `6a41a88` |
| P0 | `corm_stmt_cache_create` / `corm_pool_create` 引入 `goto cleanup` | 统一初始化错误路径 | `6a41a88` |
| P1 | 拆分 `sqlite_bind_params` | 提取 `sqlite_bind_value()` | `5ec4349` |
| P1 | 拆分 `corm_build_sql` | 提取 4 个 build_*_sql 辅助函数 | `5ec4349` |
| P1 | 拆分 `create_table` | 提取 `build_column_def()` | `5ec4349` |
| P1 | `corm_locked_*` 单参数宏重构 | 添加 `CORM_LOCKED_ERR_FUNC1` / `CORM_LOCKED_VAL_FUNC1` | `e20b74e` |
| P1 | 拆分 `corm_delete_internal` | 提取 `apply_soft_delete()` 和 `finalize_write_op()` | `78dcaf7` |
| P1 | 连接池 O(1) untrack | 双向链表 + `db->pool_node` | `36a85f3` |
| P2 | `_dt_cache` 哈希化 | 32 桶哈希表，O(1) datetime 查找 | `3296848` |
| 基础设施 | CMake 构建时格式检查 | `CORM_ENFORCE_FORMAT_ON_BUILD` 选项 | `0d79dd5` |
| 基础设施 | AGENTS.md / IMPROVEMENT_PLAN.md | 项目规范和任务计划文档 | `e95ce83` / `ec8bad3` |

---

## 3. P0 阶段：正确性修复（无遗留）

经审查，P0 阶段所有问题已在本次会话中完成，无遗留任务。

---

## 4. P1 阶段：可维护性改进（剩余任务）

### P1-1：多参数 `corm_locked_*` 包装函数的替代方案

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

### P1-2：查询构建器错误上下文增强

**问题描述**：  
`src/builder.c` 中 `corm_build_sql()` 使用粘性 `build_err` 字段记录构建错误，但执行阶段（`src/query_exec.c` 中的 `query_exec()` 等）无法获取构建时的 SQL 上下文。当查询执行失败时，错误信息缺少构建阶段的 SQL 字符串，不利于调试。

**涉及文件**：
- `src/query.c`（`corm_query_t` 结构体）
- `src/builder.c`（`corm_build_sql()`）
- `src/query_exec.c`（`query_exec()`、执行入口）
- `src/internal/corm_internal.h`（如需新增字段）

**可行方案**：
1. 在 `corm_query_t` 中新增 `last_build_sql` 字段（`corm_strbuf_t`），在 `corm_build_sql()` 成功后保存生成的 SQL。
2. 在查询执行入口（`query_exec()`）中，若执行失败，将 `last_build_sql` 的内容附加到错误上下文中。
3. 确保 `corm_query_free()` 和 `corm_query_reset()` 正确释放 `last_build_sql`。

**验收标准**：
- `corm_build_sql()` 成功后，`q->last_build_sql` 包含完整生成的 SQL
- 查询执行失败时，错误信息可关联到构建的 SQL
- `corm_query_free()` / `corm_query_reset()` 正确释放 `last_build_sql`，无内存泄漏
- `make -j$(nproc)` 无错误，28 个 CTest 全部通过
- ASan 构建无内存泄漏报告

**预估工时**：2 小时

**依赖**：无

---

### P1-3：错误处理一致性 — 查询构建器和缓存层错误上下文

**问题描述**：  
核心层错误处理使用 `corm_error_t` 带 SQL/backend/os_errno 字段，但查询构建器和缓存层的错误上下文不一致。查询构建器仅返回 `corm_err_t` 代码，缓存层同样缺少 SQL 上下文，导致上层调用者难以定位问题来源。

**涉及文件**：
- `src/query.c`、`src/builder.c`
- `src/cache/cache.c`
- `src/internal/corm_internal.h`

**可行方案**：
1. 审查查询构建器和缓存层的所有错误返回路径，确保关键错误携带足够的上下文（如 SQL 片段、表名、缓存键）。
2. 在 `corm_error_t` 中已有 `sql` 字段，确保查询构建器生成的 SQL 在执行失败时能传递到该字段。

**验收标准**：
- 查询构建器和缓存层的主要错误路径均携带上下文信息
- `make -j$(nproc)` 无错误，28 个 CTest 全部通过

**预估工时**：2 小时

**依赖**：P1-2

---

### P1-4：内存所有权文档化 — 结果集引用计数使用规范

**问题描述**：  
`corm_result_t` 使用引用计数支持多线程共享，但文档和代码注释中未明确说明用户必须配对调用 `corm_result_retain()` / `corm_result_release()`，易导致使用后释放（UAF）或内存泄漏。

**涉及文件**：
- `include/corm/result.h`
- `src/result.c`
- `AGENTS.md`

**可行方案**：
1. 在 `include/corm/result.h` 中为 `corm_result_retain()` 和 `corm_result_release()` 添加明确的所有权转移说明。
2. 在 `AGENTS.md` 中增加“结果集内存所有权”小节，说明引用计数使用规范。
3. 在 `corm_result_new()` 等函数注释中说明初始引用计数为 1。

**验收标准**：
- `result.h` 中所有引用计数相关函数均有明确的所有权说明
- `AGENTS.md` 包含结果集内存所有权章节
- 无代码逻辑变更，28 个 CTest 全部通过

**预估工时**：1 小时

**依赖**：无

---

## 5. P2 阶段：性能优化（剩余任务）

### P2-1：异步查询取消/超时机制

**问题描述**：  
`src/async.c` 中 `corm_future_t` 支持 pthread 工作线程和条件变量等待，但缺少查询取消和超时控制。长时间运行的异步查询无法被中断，可能导致连接被长期占用。

**涉及文件**：
- `src/async.c`
- `include/corm/future.h`
- `src/internal/async.h`

**可行方案**：
1. 为 `corm_future_t` 新增超时参数（`corm_future_wait_timeout()`）。
2. 新增 `corm_future_cancel()` 接口，设置取消标志，工作线程在执行前检查标志。
3. 对于已在执行中的查询，依赖后端驱动的查询超时（如 SQLite `sqlite3_interrupt()`、PostgreSQL `statement_timeout`）。

**验收标准**：
- 新增 `corm_future_wait_timeout()` 和 `corm_future_cancel()` 接口
- 工作线程在执行前检查取消标志
- `make -j$(nproc)` 无错误，28 个 CTest 全部通过

**预估工时**：3 小时

**依赖**：无

---

### P2-2：连接池健康检查线程优化

**问题描述**：  
`src/internal/pool.c` 中健康检查线程使用固定间隔（`min_ttl_ms / 4`，范围 100ms–10s），对连接使用模式变化不敏感。在突发流量场景下，空闲连接回收可能不及时。

**涉及文件**：
- `src/internal/pool.c`

**可行方案**：
1. 根据空闲连接数量动态调整健康检查间隔（空闲连接多时缩短间隔，空闲连接少时延长间隔）。
2. 或在 `corm_pool_release()` 时触发轻量级健康检查，避免依赖后台线程轮询。

**验收标准**：
- 健康检查间隔根据空闲连接数动态调整
- `test_pool_torture` 高并发测试通过
- `make -j$(nproc)` 无错误，28 个 CTest 全部通过

**预估工时**：2 小时

**依赖**：P1-3（连接池 O(1) untrack 已完成）

---

### P2-3：MongoDB 驱动 stub 完善（可选）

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

## 6. 实施顺序建议

```
第 1 周：P1 阶段核心任务
  ├── P1-1：确认多参数 locked_* 宏无更优方案，保持现状并规范风格
  ├── P1-2：查询构建器错误上下文增强（last_build_sql 字段）
  └── P1-3：错误处理一致性 — 查询构建器和缓存层错误上下文
  → 提交并验证 CI 通过

第 2 周：P1 阶段文档任务
  └── P1-4：结果集引用计数所有权文档化
  → 提交并验证 CI 通过

第 3 周：P2 阶段性能任务（根据实际需求决定是否执行）
  ├── P2-1：异步查询取消/超时机制
  ├── P2-2：连接池健康检查线程优化
  └── P2-3：MongoDB 驱动完善（可选）
  → 提交并验证 CI 通过
```

---

## 7. 验收检查清单（每项任务完成后）

- [ ] `cmake -B build -DCMAKE_BUILD_TYPE=Release -DCORM_BUILD_TESTS=ON -DCORM_ENFORCE_FORMAT_ON_BUILD=ON` 配置成功
- [ ] `cmake --build build --parallel $(nproc)` 无编译错误和警告
- [ ] `clang-format --dry-run -Werror` 对所有修改文件通过
- [ ] `cd build && ctest --output-on-failure` 28/28 全部通过
- [ ] 如启用 ASan：`cmake -B build-asan -DCORM_ENABLE_ASAN=ON` 构建并运行测试，无内存泄漏
- [ ] `git commit` 提交信息符合 conventional commit 规范（`fix:`/`refactor:`/`perf:`/`docs:`）
- [ ] `git push origin master` 推送成功
- [ ] GitHub CI 全部通过（build-and-test + format check + clang-tidy）

---

## 8. 文档同步要求

每项任务完成后，如涉及公共 API 变更或构建选项变更，须同步更新：
- `AGENTS.md`
- `README.md`（如涉及用户可见行为）
- `docs/` 下相关文档（如 `ARCHITECTURE.md`）

---

## 9. 风险提示

| 风险 | 等级 | 缓解措施 |
|------|------|----------|
| 多参数 macro 受 C 预处理器限制 | 中 | 确认无更优方案后保持手动包装函数，仅规范代码风格 |
| 查询构建器错误上下文变更导致行为差异 | 低 | 新增字段不修改现有返回值，仅在错误路径附加上下文 |
| 异步查询取消机制复杂度 | 中 | 先实现 wait_timeout，cancel 标志仅在执行前检查，不中断已执行查询 |
| MongoDB 驱动需要外部依赖 | 低 | 标记为可选，仅在有 `libmongoc` 时构建 |

---

## 10. 预计总工时

| 阶段 | 任务数 | 预估工时 |
|------|--------|----------|
| P1 | 4 项 | ~5.5 小时 |
| P2 | 3 项（含 1 项可选）| ~7+ 小时 |
| **合计** | **7 项** | **~12.5+ 小时** |

---