# CORM — Agent Guidelines

本文件为在 CORM 项目上工作的代理提供简明规范要求。详细内容见 `docs/CONTRIBUTING.md`、`.clang-format`、`.clang-tidy`。

## 1. 编译与构建

- **C 标准**: C11 (`CMAKE_C_STANDARD 11`, `CMAKE_C_STANDARD_REQUIRED ON`)
- **构建系统**: CMake 3.10+
- **基础构建**:
  ```bash
  mkdir build && cd build
  cmake .. -DCMAKE_BUILD_TYPE=Release -DCORM_BUILD_TESTS=ON
  make -j$(nproc)
  ctest --output-on-failure
  ```
- **构建时强制格式检查**（每次 `make` 都会先运行 `clang-format --dry-run -Werror`，不通过则构建失败）:
  ```bash
  cmake .. -DCORM_ENFORCE_FORMAT_ON_BUILD=ON
  ```
  不开启时，仅可手动运行 `make check-format` 或 `cmake --build build --target check-format`。
- ** sanitizer 构建**（不可组合 ASan+TSan/UBSan+TSan）:
  ```bash
  cmake .. -DCORM_ENABLE_ASAN=ON   # AddressSanitizer
  cmake .. -DCORM_ENABLE_UBSAN=ON  # UndefinedBehaviorSanitizer
  cmake .. -DCORM_ENABLE_TSAN=ON   # ThreadSanitizer
  ```
- **后端选项**: `CORM_WITH_SQLITE3`/`CORM_WITH_MYSQL`/`CORM_WITH_POSTGRES`/`CORM_WITH_MONGODB`/`CORM_WITH_ORACLE`/`CORM_WITH_REDIS` (默认 ON，MONGODB/ORACLE 缺失依赖时为 stub)

## 2. 代码格式 (clang-format)

- **指定版本**: **`clang-format` 19**（主版本必须为 `19.x`，与 `.github/workflows/ci.yml` 中 `jidicula/clang-format-action@v4.14.0` 的 `clang-format-version: '19'` 保持严格一致）
  - **禁止**使用其他主版本（如 `clang-format` 20+ / 23）对仓库文件执行 `-i` 格式化：不同主版本在 `AlignConsecutiveDeclarations`、designated initializers、trailing comments 等规则上存在排版差异，会导致 CI `Format check` 失败。
  - 若本机默认 `clang-format` 不是 19，优先使用 `clang-format-19`，或通过 CI 同款镜像运行：
    ```bash
    docker run --rm -v "$(pwd):/work" -w /work ghcr.io/jidicula/clang-format:19 clang-format --dry-run -Werror <file>
    docker run --rm -v "$(pwd):/work" -w /work ghcr.io/jidicula/clang-format:19 clang-format -i <file>
    ```
- 配置文件: `.clang-format` (BasedOnStyle: LLVM)
- 关键规则:
  - 缩进: 4 空格，不用 Tab
  - 列限制: 100 列
  - 大括号: Linux 风格 (`BreakBeforeBraces: Linux`)
  - 指针对齐: 左对齐 (`PointerAlignment: Left`)
  - 连续声明对齐: 开启
  - 短块/短 if/短循环: 不允许单行
- 提交前检查（确认 `clang-format-19 --version` 主版本为 19）:
  ```bash
  clang-format-19 --dry-run -Werror <file>
  clang-format-19 -i <file>     # 应用格式化
  ```
- CI 会自动使用 `clang-format` 19 检查格式，格式不通过会失败。

## 3. 静态分析 (clang-tidy)

- 配置文件: `.clang-tidy`
- 启用的检查组: `clang-diagnostic-*`, `clang-analyzer-*`, `bugprone-*`, `performance-*`, `readability-*`, `modernize-*`
- 部分规则被禁用（见 `.clang-tidy` 详细列表）
- `WarningsAsErrors`: `clang-diagnostic-*`, `clang-analyzer-*`
- 启用方式: `cmake -DCORM_ENABLE_CLANG_TIDY=ON`，然后 `make check-tidy`

## 4. 代码风格要点

- 错误处理: 优先使用 `goto cleanup` 模式，确保初始化函数在错误路径释放所有资源（跟踪 `lock_init`/`reg_init`/`cache_created` 等标志）
- 避免重复声明: 头文件中同一函数只声明一次
- 长函数拆分: 提取聚焦的辅助函数，避免超长 `switch` 或嵌套循环
- 锁包装: 单参数 `corm_locked_*` 包装函数优先使用 `CORM_LOCKED_ERR_FUNC1` / `CORM_LOCKED_VAL_FUNC1` 宏
- 实验性代码: `src/memory/`（arena/slab/pool_alloc）不属于 `libcorm` 目标，头文件需标记 `@experimental`，不得用于生产代码
- RAII: 使用 `CORM_AUTO_DB` / `CORM_AUTO_TX` / `CORM_AUTO_RESULT` 宏自动清理资源
- 敏感内存: 使用 `corm_secure_zero()` 清理包含密码/DSN 的内存，防止编译器优化掉清零操作
- 文件分区顺序（`.c` 源文件自上而下）:
  1. 文件头注释与特性测试宏（如 `_POSIX_C_SOURCE`）
  2. `#include` 区（全部头文件，含 `#ifdef CORM_HAVE_*` 条件第三方库头文件，禁止写在函数之后）
  3. 文件级常量与宏（`#define`）
  4. 文件级类型定义（`enum`、`struct`、`typedef`）
  5. 文件级全局 / `static` / `_Thread_local` 变量定义
  6. 必要的 `static` 前向声明
  7. `static` 内部辅助函数
  8. 对外公共 API 实现（允许文件末尾保留只读 vtable，如 `static [const] corm_backend_t` / `corm_cache_ops_t`）
- 体积与复杂度阈值:
  - 单个 `.c` 源文件：建议 <= 800 行，硬上限 1200 行
  - 单个函数体：建议 <= 80 行，硬上限 120 行；最大嵌套深度 <= 5 层
  - 布局与体积门禁检查：`python3 scripts/check_style_layout.py`

## 5. 分支与提交

- 分支命名: `feat/my-feature` / `fix/xxx` / `docs/xxx`
- 提交信息: 使用 conventional commit 前缀 (`fix:`, `refactor:`, `docs:`, `feat:`)
- 每个 PR 应包含测试（如新增或修改行为）
- 小而聚焦的 PR 优先于大单体 PR

## 6. 测试

- 测试框架: CTest (29 个测试套件)
- 运行: `ctest --output-on-failure` (在 `build/` 目录下)
- 集成测试需要 MySQL/PostgreSQL/MongoDB/Redis 服务（CI 中通过服务容器提供）
- Fuzzer: `fuzzers/fuzz_builder.c`, `fuzzers/fuzz_dialect.c`

## 7. 公共头文件 C++ 兼容性

- 所有 `include/corm/*.h` 必须能用 `g++ -fsyntax-only -xc++` 编译通过（CI 检查）
- 使用 `extern "C"` 保护 C++ 兼容

## 8. 目录结构（关键）

```
include/corm/       # 公共头文件（模块化）
src/core/           # 核心入口、事务、错误、结果集、日期时间
src/query/          # 查询构建、校验、执行、预加载、批量、SQL 拼接与表达式
src/model/          # 模型注册、字段映射与 Schema 序列化
src/migration/      # 自动建表与版本化迁移管理
src/runtime/        # 连接池、预处理语句缓存与异步执行器
src/backend/        # 数据库驱动（sqlite3/mysql/postgres/mongodb/oracle）
src/cache/          # 缓存层（内存 LRU & Redis）
src/internal/       # 纯内部私有头文件（corm_internal.h/pool.h/hash.h 等）
src/memory/         # 实验性分配器（不在 libcorm 中）
tests/              # CTest 测试套件
benchmark/          # 性能基准
fuzzers/            # LLVM 模糊测试
tools/corm-gen/     # 代码生成器 CLI
docs/               # 架构、驱动指南、RFC
```

## 9. 结果集内存所有权

`corm_result_t` 使用线程安全的引用计数管理内存：

- `corm_result_new()` 返回引用计数为 1 的结果，调用者拥有此引用，必须调用 `corm_result_release()` 释放
- `corm_result_retain()` 增加引用计数，用于多线程共享结果；每个 retain 必须配对一个 release
- `corm_result_release()` 减少引用计数，归零时释放所有内存（行数据、列名、datetime 缓存、预加载结果）
- 使用 `CORM_AUTO_RESULT` RAII 宏可自动调用 `corm_result_release()`，避免遗漏释放
- 切勿在未配对 retain/release 的情况下跨线程共享结果指针

## 10. 预处理语句缓存所有权

`corm_stmt_cache_t` 管理预处理语句的生命周期：

- `corm_stmt_cache_put(cache, sql, stmt)`: 缓存接管 `stmt` 的所有权。调用者不得在成功 put 后释放 `stmt`。缓存会在条目被逐出或缓存销毁时调用 `entry_destroy_fn`（若设置）或 `free()`。
- `corm_stmt_cache_get(cache, sql)`: 返回缓存的 stmt 指针。所有权仍归缓存；调用者不得释放返回的指针。
- `corm_stmt_cache_remove(cache, sql)`: 将条目从缓存中移除，并将 `stmt` 的所有权转移给调用者。调用者负责释放返回的指针。
- `entry_destroy_fn`: 缓存在条目被逐出或销毁时调用。若为 NULL，缓存将对 stmt 指针调用 `free()`。

## 11. 常用命令速查

```bash
# 格式化检查（必须使用 clang-format 19.x，与 CI 一致）
clang-format-19 --dry-run -Werror src/corm.c

# 应用格式化（必须使用 clang-format 19.x）
clang-format-19 -i src/corm.c

# 构建并测试
cmake -B build -DCMAKE_BUILD_TYPE=Debug -DCORM_BUILD_TESTS=ON
cmake --build build --parallel $(nproc)
cd build && ctest --output-on-failure

# 静态分析
cmake -B build -DCORM_ENABLE_CLANG_TIDY=ON
cmake --build build --target check-tidy

# ASan 构建测试
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DCORM_ENABLE_ASAN=ON
cmake --build build-asan
cd build-asan && ctest --output-on-failure
```
