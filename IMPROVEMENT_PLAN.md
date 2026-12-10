# CORM 项目代码完善度改进任务计划

## 1. 概述

本计划针对 **已实现功能** 的代码完善度问题进行改进，**不考虑新增功能**。问题来源于对 CORM 项目源代码的完整审查，涉及连接核心、查询构建器、结果集、连接池、后端驱动、缓存系统、异步查询、模型迁移等模块。

改进按优先级分为三个阶段：
- **P0（高优先级）**：影响正确性，可能导致编译错误、资源泄漏或未定义行为，必须优先修复。
- **P1（中优先级）**：影响可维护性，代码重复、长函数、性能瓶颈，应在 P0 完成后处理。
- **P2（低优先级）**：影响性能边缘情况，可在 P1 完成后根据实际需求选择性处理。

---

## 2. 任务总览

| 阶段 | 任务数 | 预估总工时 | 目标 |
|------|--------|------------|------|
| P0 | 2 | ~4 小时 | 修复可能导致编译失败和资源泄漏的正确性问题 |
| P1 | 4 | ~8 小时 | 消除代码重复，拆分长函数，优化连接池性能 |
| P2 | 2 | ~4 小时 | 优化边缘场景性能 |

---

## 3. P0 阶段：正确性修复（必须先完成）

### P0-1：修复 query.c 中的隐式函数声明问题

**问题描述**：  
`src/internal/corm_internal.h` 中 `corm_is_valid_group_clause`、`corm_is_valid_having_clause`、`corm_is_valid_set_expr`、`corm_is_valid_join_clause` 的声明与 `src/query.c` 中的使用顺序不一致。在某些编译器下，函数使用处可能先被隐式声明为 `int()`，后定义为 `_Bool()`，导致编译错误（conflicting types）。

**涉及文件**：
- `src/internal/corm_internal.h`
- `src/query.c`

**验收标准**：
- `make -j$(nproc)` 无编译警告或错误
- `clang-format --dry-run -Werror` 通过
- 28 个 CTest 全部通过

**预估工时**：1 小时

**依赖**：无

---

### P0-2：审查并统一所有初始化函数的错误路径资源释放

**问题描述**：  
`corm_open_with_config()`、`corm_stmt_cache_create()`、`corm_pool_create()` 已重构为 `goto cleanup` 模式，但其他初始化函数（如后端驱动的 `open` 实现、语句缓存 `put` 等）仍可能存在手动清理代码，容易在未来修改时遗漏资源释放，导致内存泄漏或句柄泄漏。

**涉及文件**：
- `src/backend/sqlite3.c`（`sqlite_open` 等）
- `src/backend/mysql.c`
- `src/backend/postgres.c`
- `src/internal/stmt_cache.c`（`corm_stmt_cache_put` 错误路径）
- `src/corm.c`（其他初始化路径）

**验收标准**：
- 所有初始化函数在错误路径均释放已分配资源（mutex、句柄、缓存、内存等）
- 使用 ASan 构建运行 28 个 CTest，无内存泄漏报告
- `clang-tidy` 无 `clang-analyzer-*` 警告（作为 WarningsAsErrors）

**预估工时**：3 小时

**依赖**：P0-1

---

## 4. P1 阶段：可维护性改进

### P1-1：扩展 CORM_LOCKED_* 宏覆盖多参数包装函数

**问题描述**：  
`src/corm.c` 中 `corm_locked_exec`、`corm_locked_exec2`、`corm_locked_query`、`corm_locked_insert_record`、`corm_locked_insert_batch`、`corm_locked_update_query`、`corm_locked_delete_query`、`corm_locked_aggregate_query`、`corm_locked_escape_string`、`corm_locked_describe_table`、`corm_locked_describe_indexes`、`corm_locked_advisory_lock`、`corm_locked_advisory_unlock`、`corm_locked_create_index`、`corm_locked_drop_index` 等 15 个包装函数结构高度重复，均为“检查 NULL → 加锁 → 调用 backend_real→fn → 解锁 → 返回”。目前宏仅覆盖单参数 `corm_err_t` 返回和单参数值返回的情况。

**涉及文件**：
- `src/corm.c`

**验收标准**：
- 多参数包装函数通过宏生成，消除重复样板代码
- 函数签名与调用点完全兼容（无行为变化）
- `make -j$(nproc)` 无错误
- 28 个 CTest 全部通过

**预估工时**：3 小时

**依赖**：P0-2

---

### P1-2：拆分剩余长函数

**问题描述**：  
以下函数仍较长，包含多个逻辑职责，建议拆分为聚焦的辅助函数：
- `src/query.c`：`corm_query_free_structured_fields`、查询执行分支
- `src/query_exec.c`：`corm_update_internal`、`corm_delete_internal`、关系预加载逻辑
- `src/migration.c`：`create_table` 已部分拆分，但仍可进一步细化
- `src/builder.c`：`build_insert_sql` 中的 Upsert/RETURNING 逻辑可拆分

**涉及文件**：
- `src/query.c`
- `src/query_exec.c`
- `src/migration.c`
- `src/builder.c`

**验收标准**：
- 单个函数行数不超过 120 行（不含注释和空行）
- 每个辅助函数只承担一个明确职责
- `make -j$(nproc)` 无错误
- 28 个 CTest 全部通过

**预估工时**：3 小时

**依赖**：P1-1

---

### P1-3：优化连接池 active_head 线性查找为 O(1)

**问题描述**：  
`src/internal/pool.c` 中 `pool_untrack_active()` 使用单向链表 `active_head` 查找待释放连接，复杂度 O(N)。在高并发场景下，大量连接同时释放时会成为性能瓶颈。

**涉及文件**：
- `src/internal/pool.h`（`corm_pool_t` 结构体）
- `src/internal/pool.c`（`pool_track_active`、`pool_untrack_active`、`corm_pool_release` 等）

**验收标准**：
- `pool_untrack_active` 时间复杂度降至 O(1)（如使用哈希表或双向链表+节点指针）
- `test_pool_torture` 测试通过（高并发释放场景）
- 无内存泄漏（ASan 检查）

**预估工时**：2 小时

**依赖**：P1-2

---

## 5. P2 阶段：性能优化（可选）

### P2-1：优化 `_dt_cache`  datetime 字符串缓存为 O(1) 查找

**问题描述**：  
`src/result.c` 中 `_dt_cache` 为链表结构，查找复杂度 O(N)。在大结果集（数万行）且包含 datetime 字段的查询中，重复查找会影响性能。

**涉及文件**：
- `src/result.c`
- `src/internal/corm_internal.h`（如需新增结构体）

**验收标准**：
- datetime 字符串缓存查找复杂度降至 O(1) 或 O(log N)
- 大结果集查询性能无回归（benchmark 对比）

**预估工时**：2 小时

**依赖**：P1-3

---

### P2-2：优化 `append_with_placeholders` 单次扫描所有占位符

**问题描述**：  
`src/builder.c` 中 `append_with_placeholders()` 对每个 `?` 占位符都调用 `corm_find_next_placeholder()`，导致对同一文本重复扫描。对于包含大量占位符的查询（如 batch INSERT），性能可优化。

**涉及文件**：
- `src/builder.c`
- `src/internal/corm_internal.h`（如需新增辅助函数）

**验收标准**：
- 占位符重写在单次扫描中完成
- batch 插入 benchmark 性能无回归

**预估工时**：2 小时

**依赖**：P2-1

---

## 6. 实施顺序建议

```
第 1 周：P0 阶段
  ├── P0-1：修复 query.c 隐式声明问题
  └── P0-2：审查并统一错误路径资源释放
  → 提交并验证 CI 通过

第 2 周：P1 阶段
  ├── P1-1：扩展 CORM_LOCKED_* 宏
  ├── P1-2：拆分剩余长函数
  └── P1-3：优化连接池 O(N) 查找
  → 提交并验证 CI 通过

第 3 周：P2 阶段（根据实际性能需求决定是否执行）
  ├── P2-1：优化 _dt_cache 为 O(1)
  └── P2-2：优化 append_with_placeholders 单次扫描
  → 提交并验证 CI 通过
```

---

## 7. 验收检查清单（每项任务完成后）

- [ ] `cmake -B build -DCMAKE_BUILD_TYPE=Release -DCORM_BUILD_TESTS=ON -DCORM_ENFORCE_FORMAT_ON_BUILD=ON` 配置成功
- [ ] `cmake --build build --parallel $(nproc)` 无编译错误和警告
- [ ] `clang-format --dry-run -Werror` 对所有修改文件通过
- [ ] `cd build && ctest --output-on-failure` 28/28 全部通过
- [ ] 如启用 ASan：`cmake -B build-asan -DCORM_ENABLE_ASAN=ON` 构建并运行测试，无内存泄漏
- [ ] `git commit` 提交信息符合 conventional commit 规范（`fix:`/`refactor:`/`perf:`）
- [ ] `git push origin master` 推送成功
- [ ] GitHub CI 全部通过（build-and-test + format check + clang-tidy）

---

## 8. 文档同步要求

每项任务完成后，如涉及公共 API 变更或构建选项变更，须同步更新：
- `AGENTS.md`
- `README.md`（如涉及用户可见行为）
- `docs/` 下相关文档（如 `ARCHITECTURE.md`）

---

## 9. 已完成任务（供参考）

以下任务在本次会话中已完成，无需重复：

| 任务 | 说明 | 提交 |
|------|------|------|
| 清理 `corm_internal.h` 重复声明 | 删除了 4 个函数各重复 3 次的声明 | `5364985` |
| `corm_open_with_config` 引入 `goto cleanup` | 统一错误路径资源释放 | `6a41a88` |
| `corm_stmt_cache_create` / `corm_pool_create` 引入 `goto cleanup` | 统一初始化错误路径 | `6a41a88` |
| 拆分 `sqlite_bind_params` | 提取 `sqlite_bind_value` | `5ec4349` |
| 拆分 `corm_build_sql` | 提取 4 个 build_*_sql 辅助函数 | `5ec4349` |
| 拆分 `create_table` | 提取 `build_column_def` | `5ec4349` |
| `corm_locked_*` 宏重构 | 添加 `CORM_LOCKED_ERR_FUNC1` / `CORM_LOCKED_VAL_FUNC1` | `e20b74e` |
| 实验性头文件标记 | 添加 `@experimental` 到 arena/slab/pool_alloc 头文件 | `4e253d2` |
| CMake 构建时格式检查 | 添加 `CORM_ENFORCE_FORMAT_ON_BUILD` 选项 | `0d79dd5` |
| AGENTS.md | 添加项目规范文档 | `e95ce83` |

---

## 10. 风险提示

| 风险 | 等级 | 缓解措施 |
|------|------|----------|
| 宏重构导致函数签名不匹配 | 中 | 修改后必须完整编译并运行全部 28 个 CTest |
| 连接池数据结构变更导致竞态 | 高 | P1-3 修改后必须运行 `test_pool_torture` 高并发测试 |
| ASan 误报（预分配内存） | 低 | ASan 测试时使用 `detect_leaks=0`（如 CI 配置所示） |

---