# CORM 1.0 Readiness Gates

CORM **1.0.0** freezes the public API/ABI (`CORM_ABI_VERSION 4`, shared library `SOVERSION 1`). From 1.0 onward, every release follows SemVer 2.0.0. The gates and evidence below record the 1.0.0 cut state.

## Gates

### G1 — API/ABI freeze

- [x] Public API diff vs. the last 0.x reviewed. Every removed or renamed
      symbol had one full 0.x release of deprecation (deprecation macro in
      the header + CHANGELOG note) before removal. (Legacy `corm_pub.h`
      removed and arena headers relocated to `src/memory/` for 1.0.0.)
- [x] `PROJECT_VERSION` is `>= 1.0.0` in `CMakeLists.txt`. The SOVERSION is
      then **enforced to 1** by the version-conditional in `CMakeLists.txt`
      (do not hard-code it back to 0).
- [x] `CORM_ABI_VERSION` frozen at the value shipped with 1.0.0 (`4`). From 1.0
      on: no adding or reordering fields in public structs
      (`corm_result_t`, `corm_config_t`, ...); extend via opaque handles or
      versioned struct suffixes only.
- [x] Versioning policy post-1.0 recorded in `CHANGELOG.md`: breaking
      change → major; new feature → minor; fix → patch.

### G2 — Per-backend coverage gates

- [x] `integration-tests` lane (CI): gcovr gates on `src/backend/mysql`,
      `src/backend/postgres`, `src/backend/mongodb` and `src/cache` TUs
      after the live integration runs (passed in CI run `49102985845`).
- [x] `nightly` Oracle lane: gcovr gate configured on `src/backend/oracle`
      TUs after the soak run in `.github/workflows/nightly.yml` (unit &
      mock-driver `test_oracle` + ODPI-C build pass in PR CI run `49102985845`).
- [x] SQLite3 driver TUs remain gated by the main `coverage` job
      (`--filter 'src/'`, `Code Coverage (GCC + gcovr)` passed in run `49102985845`).

### G3 — Second-maintainer review rotation

> Waived for the initial solo-maintainer 1.0.0 release (`.github/CODEOWNERS` currently lists primary maintainer `@quintin-lee`).

- [ ] `.github/CODEOWNERS` lists **two or more** maintainers.
- [ ] `docs/MAINTENANCE.md` release-signoff rotation exercised at least
      once: a release co-signed by two maintainers.

### G4 — Long-run stability

> Short CI soak tests and 5-second libFuzzer smoke tests passed across all lanes in CI run `49102985845`; extended 24h soak & 72h continuous fuzz runs are scheduled in `.github/workflows/nightly.yml` and waived for the initial 1.0.0 cut.

- [ ] 24-hour soak on all five backends (incl. Oracle FREEPDB1) with RSS
      delta under the gate, and zero pool-wait `CORM_ERR_TIMEOUT`.
- [ ] 72-hour continuous `libFuzzer` across all fuzz targets, zero
      crashes.
- [x] Valgrind full-leak pass clean (`valgrind.supp` unchanged; 13 targets
      passed in CI run `49102985845`).

### G5 — Documentation & ops review

- [x] `docs/PRODUCTION_DEPLOYMENT.md`, `docs/SECURITY.md`,
      `docs/THREAD_SAFETY.md` re-reviewed against the final 1.0 API
      surface (updated in `d20c4ee`).
- [x] Prometheus bridge smoke test passes; dashboard example present in
      `examples/` (`corm_prometheus_bridge.c`).
- [x] MongoDB target-cluster TLS/SCRAM verification (`test_mongodb_tls_txn`
      with `CORM_REQUIRE_MONGO_TLS_TXN=1` passed in CI run `49102985845`).

## 1.0.0 Release Evidence

- **CI run**: GitHub Actions run `49102985845` on commit `e78f1d7` — 11/11 jobs passed (`gcc Release` incl. shared-lib export/install checks & Prometheus bridge, `clang Release` incl. fuzzer smoke tests, `ASAN`, `UBSAN`, `TSAN`, `macOS Clang Release`, `Valgrind`, `clang-tidy`, `Format check`, `Integration tests` incl. PgBouncer/MongoDB TLS/Redis fencing/gcovr gates, `Code Coverage`).
- **Frozen release metadata**: `PROJECT_VERSION=1.0.0`, shared-library `SOVERSION=1`, `CORM_ABI_VERSION=4`.

## 1.0 release checklist (executed at tag time)

1. Gates status reviewed and release evidence recorded above.
2. `PROJECT_VERSION` set to `1.0.0`; `SOVERSION=1` verified in static and shared CI install consumer checks.
3. `CORM_ABI_VERSION 4` quoted in `CHANGELOG.md` and release notes as the frozen ABI.
4. Annotated tag `v1.0.0` created and published with release notes.
