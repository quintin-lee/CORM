# ABI-Compatible Refactor Implementation Plan

> **For agentic workers:** REQUIRED: Use superpowers:subagent-driven-development (if subagents available) or superpowers:executing-plans to implement this plan. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Close the `src/` include leak and the raw-SPI attribution window without breaking ABI/API for in-tree or out-of-tree users.

**Architecture:** Two independent chunks. Chunk A promotes the already-public `corm_strbuf_t` type to a real public header so no public header reaches into `internal/`. Chunk B appends an optional `exec2` op (out-params for last-id/affected) and migrates all in-tree exec+getter pairs to it; old `exec` and getters stay forever as fallback. Struct appends are append-only; `CORM_ABI_VERSION` stays 1.

**Tech Stack:** C11, CMake, pthreads (existing `backend_lock`), SQLite/MySQL/Postgres backends.

---

## File Structure

| File | Role in this plan |
|---|---|
| `include/corm/strbuf.h` (new, via `git mv`) | Public home of `corm_strbuf_t` (header-only, 136 lines) |
| `include/corm/expr.h`, `include/corm/query.h` | Repoint `#include "internal/strbuf.h"` at new public path |
| `src/internal/async.h` | Repoint internal include at new public path |
| `include/corm/backend.h` | Append `exec2` field + contract comment |
| `src/backend/{sqlite3,mysql,postgres}.c` | Implement `exec2` (exec + capture under caller's lock) |
| `src/query_exec.c`, `src/query_batch.c`, `src/async.c`, `src/corm.c` | Migrate exec+getter pairs to `exec2` |
| `CMakeLists.txt`, `CHANGELOG.md` | Version 0.1.0 → 0.2.0 + entries |

---

## Chunk A: strbuf 转正 (independently testable)

### Task A1: Move header and repoint includes

**Files:**
- Move: `src/internal/strbuf.h` → `include/corm/strbuf.h`
- Modify: `include/corm/expr.h:8`, `include/corm/query.h:8`, `src/internal/async.h:5`

- [ ] **Step 1: Move with history**

```bash
git mv src/internal/strbuf.h include/corm/strbuf.h
```

- [ ] **Step 2: Repoint the three includes (match surrounding quote style)**

In each file replace:
```c
#include "internal/strbuf.h"
```
with the same form the neighboring public includes use (check how `query.h` includes `expr.h` first; e.g. `#include "corm/strbuf.h"` if siblings use `corm/` prefix, else `#include "strbuf.h"`).

- [ ] **Step 3: Verify no public header reaches outside `include/`**

```bash
grep -rn '#include.*"internal/\|#include.*"\.\./src/' include/ && echo LEAK || echo CLEAN
```
Expected: `CLEAN`

- [ ] **Step 4: Header self-containment probe (proves leak gone)**

```bash
for h in strbuf expr query backend corm; do
  echo "#include <corm/$h.h>
int main(void){return 0;}" > /tmp/hdrt_$h.c
  gcc -fsyntax-only -I include -Wall -Wextra /tmp/hdrt_$h.c || echo "FAIL: $h"
done
```
Expected: no FAIL lines (no `src/` on the include path).

- [ ] **Step 5: Full rebuild + tests**

```bash
cmake --build build 2>&1 | grep -iE "warning|error"; ctest --timeout 60 --test-dir build 2>&1 | tail -3
```
Expected: no warnings; 24/24 pass.

- [ ] **Step 6: Commit**

```bash
git add include/corm/strbuf.h include/corm/expr.h include/corm/query.h src/internal/async.h
git commit -m "refactor(include): promote strbuf to public header, drop internal reach"
```

---

## Chunk B: exec2 原子归因 (independently testable)

### Task B1: Append `exec2` to SPI

**Files:**
- Modify: `include/corm/backend.h` (append at END of `struct corm_backend`, after last field)

- [ ] **Step 1: Append field with contract**

```c
corm_err_t (*exec2)(struct corm* db, const char* sql,
                    corm_value_t* params, int param_count,
                    int64_t* out_last_id, int* out_affected);
/**< Atomic exec + attribution. Optional: NULL means "not implemented";
 * core falls back to exec + getters (documented race for out-of-tree
 * backends). In-tree backends must implement it. Called with
 * backend_lock already held; must NOT lock. */
```

- [ ] **Step 2: Check struct end + stub table**

Find the last field of `struct corm_backend` and the sqlite stub table (`src/backend/sqlite3.c`, `.exec = NULL` block) — stub gets `.exec2 = NULL`.

### Task B2: Implement `exec2` in 3 backends (one sub-task each, same pattern)

**Files:** `src/backend/sqlite3.c`, `src/backend/mysql.c`, `src/backend/postgres.c`

Pattern per backend (mirror the existing `exec` body, capture IDs before return):
```c
static corm_err_t
sqlite_exec2(corm_t* db, const char* sql, corm_value_t* params, int param_count,
             int64_t* out_last_id, int* out_affected)
{
    corm_err_t err = sqlite_exec(db, sql, params, param_count);
    if (err == CORM_OK) {
        if (out_last_id) *out_last_id = sqlite3_last_insert_rowid(handle);
        if (out_affected) *out_affected = sqlite3_changes(handle);
    }
    return err;
}
```
(MySQL: `mysql_insert_id` / `mysql_affected_rows`; Postgres: per existing getter logic.)

- [ ] **Step 1 per backend: add function + register `.exec2 = xxx_exec2` in ops table**
- [ ] **Step 2: rebuild, expect zero warnings**

### Task B3: Migrate in-tree call sites

**Files:** `src/query_exec.c` (3 sites: insert/update/delete), `src/query_batch.c` (2 sites), `src/async.c` (2 sites), `src/corm.c` (locked wrapper fallback)

Pattern (all call sites already hold `backend_lock` via the locked-ops path):
```c
if (bt->exec2)
    err = bt->exec2(db, sql, params, n, &last_id, &affected);
else
    err = bt->exec(db, sql, params, n); /* + legacy getter pair */
```
`src/corm.c` `corm_locked_exec` keeps its signature; add a `corm_locked_exec2` used by the migrated sites, or extend in place if no external callers exist (check first).

Out of scope (do NOT touch): `op_exec_adaptor` (no getter follows it), batch-insert arithmetic counts, raw-SPI direct users (covered by contract comment).

- [ ] **Step 1: Migrate query_exec.c ×3, rebuild**
- [ ] **Step 2: Migrate query_batch.c ×2 + async.c ×2, rebuild**
- [ ] **Step 3: Concurrency reproducer (TDD GREEN check)**

Reuse the attribution-round pattern: 8 threads × 300 insert rounds with per-thread sentinel payloads, verify `last_id`/`affected` never cross-attributed; run under TSan. Expected: 0 mismatches, TSan silent.
- [ ] **Step 4: Full suite**

```bash
cmake --build build 2>&1 | grep -iE "warning|error"; ctest --timeout 60 --test-dir build 2>&1 | tail -3
```
Expected: no warnings; 24/24 pass.
- [ ] **Step 5: Commit**

```bash
git add include/corm/backend.h src/backend/ src/query_exec.c src/query_batch.c src/async.c src/corm.c
git commit -m "feat(spi): add optional exec2 for atomic exec attribution"
```

---

## Chunk C: Version + changelog (after A+B green)

- [ ] **Step 1: Bump `project(corm VERSION 0.1.0` → `0.2.0` in `CMakeLists.txt:2`**
- [ ] **Step 2: Check for other version literals** (`grep -rn "0\.1\.0" --include="*.in" --include="*.h" .`, e.g. `corm.pc.in`, `config.h`) and bump consistently
- [ ] **Step 3: CHANGELOG `[Unreleased]` → `## [0.2.0]` with entries for strbuf promotion + exec2 + BUSY/attribution fixes if unlisted**
- [ ] **Step 4: Rebuild + ctest 24/24, commit as `chore(release): bump to 0.2.0`**

---

## Notes for executor

- Skill note: no subagents in this harness — execute in-session with review checkpoints after each chunk; reviewer loop replaced by self-review against the checkbox outputs.
- `backend_lock` is recursive: `exec2` must NOT lock (documented in contract).
- Never `git push`; commits only on explicit per-chunk success.
