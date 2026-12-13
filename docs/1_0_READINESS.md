# CORM 1.0 Readiness Gates

CORM is currently `0.x`: every minor release **may** extend or break the
API/ABI (the shared library ships `SOVERSION 0`). `1.0.0` is the freeze
point. **Do not tag 1.0.0 until every gate below is green and recorded in
the release notes.** The 0.x → 1.0 delta is the API-stability contract;
everything after 1.0 follows SemVer.

## Gates

### G1 — API/ABI freeze

- [ ] Public API diff vs. the last 0.x reviewed. Every removed or renamed
      symbol had one full 0.x release of deprecation (deprecation macro in
      the header + CHANGELOG note) before removal.
- [ ] `PROJECT_VERSION` is `>= 1.0.0` in `CMakeLists.txt`. The SOVERSION is
      then **enforced to 1** by the version-conditional in `CMakeLists.txt`
      (do not hard-code it back to 0).
- [ ] `CORM_ABI_VERSION` frozen at the value shipped with 1.0.0. From 1.0
      on: no adding or reordering fields in public structs
      (`corm_result_t`, `corm_config_t`, ...); extend via opaque handles or
      versioned struct suffixes only.
- [ ] Versioning policy post-1.0 recorded in `CHANGELOG.md`: breaking
      change → major; new feature → minor; fix → patch.

### G2 — Per-backend coverage gates

- [ ] `integration-tests` lane (CI): gcovr gates on `src/backend/mysql`,
      `src/backend/postgres`, `src/backend/mongodb` and `src/cache` TUs
      after the live integration runs (thresholds carry their measurement
      date in a workflow comment; ratchet, never lower, without a
      measured reason).
- [ ] `nightly` Oracle lane: gcovr gate on `src/backend/oracle` TUs after
      the soak run.
- [ ] SQLite3 driver TUs remain gated by the main `coverage` job
      (`--filter 'src/'`).

### G3 — Second-maintainer review rotation

- [ ] `.github/CODEOWNERS` lists **two or more** maintainers.
- [ ] `docs/MAINTENANCE.md` release-signoff rotation exercised at least
      once: a release co-signed by two maintainers.

### G4 — Long-run stability

- [ ] 24-hour soak on all five backends (incl. Oracle FREEPDB1) with RSS
      delta under the gate, and zero pool-wait `CORM_ERR_TIMEOUT`.
- [ ] 72-hour continuous `libFuzzer` across all fuzz targets, zero
      crashes.
- [ ] Valgrind full-leak pass clean (`valgrind.supp` unchanged or
      justified in the release notes).

### G5 — Documentation & ops review

- [ ] `docs/PRODUCTION_DEPLOYMENT.md`, `docs/SECURITY.md`,
      `docs/THREAD_SAFETY.md` re-reviewed against the final 1.0 API
      surface (no stale symbol names, BUSY matrix current, interrupt
      table current).
- [ ] Prometheus bridge smoke test passes; dashboard example present in
      `examples/`.
- [ ] MongoDB target-cluster TLS/SCRAM verification (IMPROVEMENT_PLAN
      P2-1) recorded as done on the production-shaped cluster.

## 1.0 release checklist (executed at tag time)

1. All gates G1–G5 ticked in this file, links to the evidence (CI runs,
   soak logs, review threads) in the release notes.
2. `PROJECT_VERSION` bumped to `1.0.0`; SOVERSION=1 verified in the
   install step of CI (the external-consumer check links it).
3. `CORM_ABI_VERSION` value quoted in the release notes as the frozen ABI.
4. Tag signed per `docs/MAINTENANCE.md` (rotating release signer +
   second-maintainer approval).
