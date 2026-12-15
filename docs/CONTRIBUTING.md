# Contributing to CORM

Thank you for your interest in contributing to CORM! This document provides guidelines and information for contributors.

## Table of Contents

- [Code of Conduct](#code-of-conduct)
- [How Can I Contribute?](#how-can-i-contribute)
- [Development Setup](#development-setup)
- [Submitting Changes](#submitting-changes)
- [Coding Standards](#coding-standards)
- [Testing](#testing)
- [Adding a New Backend](#adding-a-new-backend)
- [Documentation](#documentation)
- [Report Bugs / Request Features](#report-bugs--request-features)

## Code of Conduct

Be respectful, inclusive, and constructive. Harassment, trolling, or personal attacks will not be tolerated.

## How Can I Contribute?

### Reporting Bugs
1. **Search existing issues** first — someone may have reported it.
2. Include a **minimal reproducible example** (a small C program that triggers the bug).
3. State your **environment**: OS, compiler version, CORM version, backend(s) used.
4. Include **full error output** (compiler errors, runtime crashes, ASAN logs).

### Suggesting Features
1. Search existing issues to avoid duplicates.
2. Describe the **use case** — what problem does this solve?
3. If possible, sketch a **sample API** showing how you'd use it.
4. Note the **priority** for your project — this helps us triage.

### Writing Code
- Fork the repo, create a feature branch (`feat/my-feature`), make changes, submit a PR.
- Small, focused PRs are preferred over large monolithic ones.
- Every PR should include tests if it adds or modifies behavior.
- **Run `clang-format` before committing** to ensure formatting compliance.

### Writing Documentation
- Improvements to README, ARCHITECTURE, CHANGELOG, or inline comments are welcome.
- New users finding unclear docs? That's a great first contribution.

## Development Setup

### Prerequisites

| Tool | Minimum Version | Purpose |
|---|---|---|
| GCC / Clang | C99 compliant | Compiler |
| CMake | 3.10+ | Build system |
| clang-format | **19.x (exact major version)** | Code formatting (pinned to v19 in CI; do not use other major versions) |
| clang-tidy | 18+ | Static analysis (checked by CI) |
| SQLite3 dev | Any | Required for tests |
| MySQL dev (optional) | Any | MySQL backend + integration tests |
| PostgreSQL dev (optional) | Any | PostgreSQL backend + integration tests |

### Build & Test

```bash
# Configure (finds SQLite3 by default)
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Debug

# Build
make -j$(nproc)

# Run all tests
ctest --output-on-failure

# Build with specific backends and benchmarks/fuzzers
cmake .. -DCORM_WITH_SQLITE3=ON -DCORM_WITH_MYSQL=ON -DCORM_WITH_POSTGRES=ON -DCORM_ENABLE_BENCHMARKS=ON
```

### Debugging

```bash
# With AddressSanitizer (catches memory bugs)
cmake .. -DCMAKE_BUILD_TYPE=Debug -DCORM_ENABLE_ASAN=ON
make -j$(nproc)
ctest --output-on-failure

# With GDB
gdb --args tests/test_core
(gdb) run
(gdb) bt          # on crash
```

### Formatting & Static Analysis

The project uses **`clang-format` 19** (exact major version `19.x`, pinned to match CI) with LLVM style (configured in `.clang-format`) and `clang-tidy` (configured in `.clang-tidy`).

> **Version requirement:** Always use `clang-format` **19.x** (`clang-format --version` must report `19.x`). Do **not** format repository files with other major versions (such as `clang-format` 20+ / 23), because alignment rules (`AlignConsecutiveDeclarations`, designated initializers, trailing comments) differ across major versions and will fail the CI `Format check` job.

Before submitting:

```bash
# Check formatting for a specific file (using clang-format 19)
clang-format-19 --dry-run -Werror src/corm.c

# Apply formatting to all source files (using clang-format 19)
find . -path ./build -prune -o \( -name "*.c" -o -name "*.h" \) -print | xargs clang-format-19 -i --style=file

# Or run the exact CI container image if clang-format 19 is not installed locally
docker run --rm -v "$(pwd):/work" -w /work ghcr.io/jidicula/clang-format:19 clang-format --dry-run -Werror src/corm.c
docker run --rm -v "$(pwd):/work" -w /work ghcr.io/jidicula/clang-format:19 clang-format -i src/corm.c

# Run static analysis check
clang-tidy -p build src/*.c
```

The CI lint job runs the same check automatically using `jidicula/clang-format-action@v4.14.0` with `clang-format-version: '19'` (`ghcr.io/jidicula/clang-format:19`).

## Submitting Changes

### Git Workflow

1. **Create a branch** from `main`: `git checkout -b feat/my-change`
2. **Make changes** with clear, atomic commits.
3. **Format your code** with `clang-format` **19.x** (`clang-format-19 -i --style=file`).
4. **Run tests** locally before submitting: `ctest --output-on-failure`
5. **Push and open a Pull Request**.

### Maintainers & Review Rotation

Full policy: [docs/MAINTENANCE.md](MAINTENANCE.md). The short rules:

- **Two maintainers**, named in `.github/CODEOWNERS` (the enforcement floor).
  One slot is currently open pending 1.0 gate G3 (`docs/1_0_READINESS.md`).
- **No self-merge**: a PR you authored needs approval from the other
  maintainer. Emergency hotfixes may be merged by the author but require a
  retroactive review by the second maintainer within 24 hours.
- **Higher-weight paths** (`src/backend/`, `src/runtime/`, `include/corm/`,
  `CMakeLists.txt`, `tests/`) additionally need the matching CI lane green
  (integration tests, sanitizer builds) before approval.
- **Release sign-off alternates** between maintainers and requires both.

### Commit Message Format

We use [Conventional Commits](https://www.conventionalcommits.org/):

```
type(scope): description

<optional body>
```

**Types:** `feat`, `fix`, `refactor`, `docs`, `test`, `chore`, `ci`, `perf`, `style`

**Examples:**
```
fix(sqlite3): handle NULL in sqlite_escape()
feat(mysql): implement prepared statement parameter binding
docs: update ARCHITECTURE.md with result set section
style(format): apply clang-format to entire codebase
ci(github): add GitHub Actions CI workflow
chore: bump version to 0.1.0
```

### Pull Request Checklist

- [ ] Tests pass (`ctest --output-on-failure`)
- [ ] Code formatted with `clang-format` 19 (`clang-format-19 --dry-run -Werror --style=file`)
- [ ] New features include documentation
- [ ] New code includes tests
- [ ] Commit messages follow Conventional Commits
- [ ] No unrelated files changed
- [ ] No self-merge — approved by a maintainer other than the author (see Maintainers & Review Rotation)

## Coding Standards

### Style

| Rule | Convention |
|---|---|
| Indentation | 4 spaces (no tabs) |
| Line length | 100 chars max |
| Brace style | Linux (`BreakBeforeBraces: Linux`) |
| Pointer alignment | Left (`int* x`, not `int *x`) |
| Naming | `snake_case` for functions/vars, `UPPER_CASE` for macros |
| Struct types | `name_t` suffix (e.g., `corm_query_t`) |
| Enums | Same as struct types: `corm_err_t` |
| Constants | `CORM_` prefix (e.g., `CORM_OK`, `CORM_ERR_NOMEM`) |
| Cross-TU internal helpers | `corm__` double-underscore prefix (e.g., `corm__builder_qident`); plain `static` for single-TU helpers. Never expose non-`corm_` globals — static links must stay collision-free |

The authoritative formatting source is `.clang-format` (BasedOnStyle: LLVM) enforced with **`clang-format` 19.x**. Run `clang-format-19` (or `ghcr.io/jidicula/clang-format:19`) on your changes before committing.

### File Layout & Size Limits

Each `.c` file must follow a top-down section order:
1. File header comment & feature-test macros (e.g., `_POSIX_C_SOURCE`)
2. `#include` directives (including `#ifdef CORM_HAVE_*` conditional driver headers; never after functions)
3. File-scope macros & constants (`#define`)
4. File-scope types (`enum`, `struct`, `typedef`)
5. File-scope globals / `static` / `_Thread_local` variables
6. Forward `static` declarations (if needed)
7. `static` helper functions
8. Public API implementations (exception: read-only vtables such as `corm_backend_t` / `corm_cache_ops_t` may sit at EOF)

Size & complexity limits:
- `.c` file size: target <= 800 lines, hard limit 1200 lines
- Function length: target <= 80 lines, hard limit 120 lines, max nesting <= 5 levels
- Check layout & limits with: `python3 scripts/check_style_layout.py`

### C99 Compliance

- No C++ comments (`//`) — use `/* */`
- No mixed declarations and code (declare variables at top of block)
- No variable-length arrays
- Use `stdbool.h` for `bool` type
- Use `stdint.h` for fixed-width integers (`int32_t`, `int64_t`)

### Memory Safety

- **Always check malloc/calloc/realloc return values** — return `CORM_ERR_NOMEM` on failure.
- **Free in reverse order of allocation** — track ownership clearly.
- **Initialize all fields** — zero-initialize structs with `{0}` or explicit assignment.
- **Avoid double-free** — set pointers to NULL after free.
- **Use ASAN in CI** — catch leaks and use-after-free early.

### Error Handling

- Return `corm_err_t` from all functions that can fail.
- Set `db->last_err` and `db->err_msg` on error paths.
- Provide `corm_last_error(db, buf, bufsz)` for callers to retrieve the error message.
- Never leak on error — clean up allocated resources before returning error codes.

### Example Code Style

```c
/* Good: proper error handling, clean naming, LLVM-style braces */
static corm_err_t allocate_rows(corm_result_t *r, int row_count) {
  if (!r || row_count <= 0)
    return CORM_ERR_NULL;

  r->rows = (corm_value_t **)calloc((size_t)row_count, sizeof(corm_value_t *));
  if (!r->rows)
    return CORM_ERR_NOMEM;

  for (int i = 0; i < row_count; i++) {
    r->rows[i] =
        (corm_value_t *)calloc(r->column_count, sizeof(corm_value_t));
    if (!r->rows[i]) {
      /* Clean up already-allocated rows */
      for (int j = 0; j < i; j++)
        free(r->rows[j]);
      free(r->rows);
      r->rows = NULL;
      return CORM_ERR_NOMEM;
    }
  }
  return CORM_OK;
}
```

## Testing

### Test Organization

| File | Type | Purpose |
|---|---|---|
| `test_core.c` | Unit | Connection lifecycle, transactions, error handling |
| `test_model.c` | Unit | Model registry, field mapping, type helpers |
| `test_query.c` | Unit | Query builder, SQL generation, placeholders |
| `test_sqlite.c` | Integration | SQLite backend, type round-trips, NULL handling |
| `test_backend_drivers.c` | Integration | Driver registration and validation |
| `test_pool.c` | Integration | Connection pool acquire/release/destroy |
| `test_pool_torture.c` | Integration | High-concurrency multithreaded pool stress test |
| `test_migration.c` | Integration | Auto-migration CREATE TABLE & INDEX handling |
| `test_hooks.c` | Integration | Before/after CRUD hook callbacks |
| `test_full_hooks.c` | Integration | End-to-end hook lifecycle |
| `test_predicates.c` | Integration | WHERE IN, BETWEEN, NULL, NOT NULL |
| `test_preload.c` | Integration | Relation preloading (`BELONGS_TO`, `HAS_ONE`, `HAS_MANY`) |
| `test_stmt_cache.c` | Integration | LRU prepared statement cache |
| `test_soft_delete.c` | Integration | Soft delete mechanism |
| `test_logger.c` | Integration | Logger callback and timing |
| `test_corm_api.c` | Unit | Savepoint, model schema validation, API-level tests |
| `test_mysql_integration.c` | Integration | Real MySQL server integration test (optional) |
| `test_postgres_integration.c` | Integration | Real PostgreSQL server integration test (optional) |
| `bench_crud.c` | Benchmark | CRUD latency and throughput benchmarks |
| `fuzzers/fuzz_builder.c` | Fuzzer | LLVM fuzzer target for Query Builder SQL generation |
| `fuzzers/fuzz_dialect.c` | Fuzzer | LLVM fuzzer target for Dialect SQL quoting |

### Writing Tests

Each test file follows this pattern:

```c
static void test_<feature>(void) {
  corm_t *db;
  corm_err_t err = corm_open("sqlite3://:memory:", &db);
  CU_ASSERT_EQUAL(err, CORM_OK);

  /* ... test logic ... */

  corm_close(db);
}

int main(void) {
  pSuite suite = CU_add_suite("<SuiteName>", init_suite, clean_suite);
  CU_add_test(suite, "test_feature", test_feature);
  CU_basic_set_mode(CU_BRM_VERBOSE);
  CU_basic_run_tests();
  return CU_get_number_of_tests_failed() > 0 ? 1 : 0;
}
```

### Test Coverage Goals

- **Core**: connection open/close, transaction rollback, error propagation
- **Model**: all field types, hook callbacks, registry collisions
- **Query**: every query builder method, SQL injection prevention, placeholder substitution
- **Backend**: NULL values, BLOB round-trip, large integers, boolean mapping
- **Soft delete**: delete-to-update conversion, unscoped bypass, auto-filtering
- **Pool**: acquire/release cycles, max connection limit, cleanup on destroy
- **Logger**: callback invocation, timing measurement, level propagation

## Adding a New Backend

### Step-by-Step

1. **Create `src/backend/<name>/<name>.c`** implementing `corm_backend_t`:

```c
#include "corm_pub.h"
#include "internal/corm_internal.h"

#ifdef CORM_HAVE_<NAME>

/* Implement each vtable function */
static corm_err_t <name>_open(corm_t *db, const char *dsn) {
  /* Allocate connection handle, store in db->conn */
  return CORM_OK;
}

/* ... open, close, ping, exec, query, begin, commit, rollback,
      escape_string, last_insert_id, rows_affected ... */

static corm_backend_t <name>_backend = {
  .name = "<name>",
  .type = CORM_BACKEND_<NAME>,
  .open = <name>_open,
  /* ... fill all function pointers ... */
};

__attribute__((constructor))
static void <name>_register(void) {
  corm_register_backend(CORM_BACKEND_<NAME>, &<name>_backend);
}

corm_err_t corm_register_<name>_backend(void) {
  return corm_register_backend(CORM_BACKEND_<NAME>, &<name>_backend);
}

#else
/* Stub with NULL function pointers */
#endif
```

2. **Update `CMakeLists.txt`**:
   - Add `find_package` or `find_library` for the dependency
   - Add `-DCORM_HAVE_<NAME>` definition
   - Add source file to `CORM_SOURCES`
   - Link library to `corm` target

3. **Update `include/corm/backend.h`**:
   - Add `CORM_BACKEND_<NAME>` to `corm_backend_type_t` enum

4. **Update `src/dialect.c`**:
   - Add case in `corm_dialect_quote()` (identifier quote character)
   - Add case in `corm_dialect_placeholder_str()` (parameter marker)
   - Add case in `corm_dialect_autoinc()` (auto-increment syntax)
   - Add case in `corm_dialect_type_name_str()` (type mapping)
   - `corm_dialect_if_not_exists()` currently returns `"IF NOT EXISTS"` for all backends
   - LIMIT/OFFSET is emitted inline in `builder.c`; there is no standalone dialect helper

5. **Write tests** in `tests/test_<name>.c` covering basic CRUD operations.

6. **Update documentation**:
   - Add backend to README.md features table
   - Add backend to ARCHITECTURE.md
   - Update CHANGELOG.md

## Documentation

### README.md
- User-facing: quick start, features, build instructions, API reference
- Keep examples minimal and runnable
- Update when new features are added

### ARCHITECTURE.md
- Internal design for contributors
- Covers data flow, component responsibilities, design decisions
- Keep in sync with code changes

### CHANGELOG.md
- Document all notable changes per release
- Categories: Added, Changed, Fixed, Removed, Deprecated, Security
- Use imperative mood: "fix()", "add()", "update()"

## Report Bugs / Request Features

Use the GitHub issue tracker:
- **Bug reports**: label `bug`, include reproduction steps
- **Feature requests**: label `enhancement`, include use case
- **Questions**: label `question` or `discussion`

## Getting Help

- Read `ARCHITECTURE.md` to understand internal design
- Check `tests/` for usage examples
- Read `README.md` for API reference and quick start
- Ask questions via GitHub issues — we're happy to help!
