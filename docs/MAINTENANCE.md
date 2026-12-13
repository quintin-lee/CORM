# CORM — Maintainers & Review Rotation

This document defines the review-rotation and release-signoff policy. The
goal: **no PR is merged by its author alone, and no release is signed by a
single pair of eyes** — even while the project has effectively one active
committer, the second-eyes requirement is enforced, not aspirational.

## Roles

| Role | Current holder | Notes |
|---|---|---|
| Primary maintainer / release manager | `@quintin-lee` | Default CODEOWNER |
| Secondary maintainer / release manager | _TBD_ | On onboarding: add to `.github/CODEOWNERS` and to this table |

## Review rules

1. **No self-merge.** Every PR — including docs-only and CI-only changes —
   needs approval from at least one maintainer who is **not** the author.
   Until a second maintainer exists, the primary maintainer must obtain a
   recorded second-eyes pass on every PR (independent review by a trusted
   reviewer, or a documented AI-assisted review package) and link it in
   the PR before merging.
2. **CODEOWNERS is the floor.** `.github/CODEOWNERS` routes reviews;
   branch-protection settings (below) make approvals mandatory.
3. **Higher-weight paths.** Changes to `src/backend/**`, `src/runtime/**`,
   `include/corm/**`, `CMakeLists.txt`, or `tests/` require the reviewer to
   have run the matching CI lane (or the local equivalent: integration
   binary + `ctest`) before approving.
4. **Releases never ship on one signature.** See rotation below.

## Release signoff rotation

- Release signers alternate: release N is signed by maintainer A,
  release N+1 by maintainer B, and so on.
- Before cutting a tag, the signer walks the release checklist
  (`docs/1_0_READINESS.md` for 1.0; CHANGELOG checklist for point
  releases), and **both** maintainers approve the release commit/PR.
- While only one maintainer exists, a release additionally requires a
  recorded independent review of the full diff; the review link goes into
  the release notes.

## Repo settings (action items)

- [ ] Branch protection on `master`: require 1 approving review; require
      the CI matrix + integration + coverage checks; no force-pushes.
- [ ] Second maintainer added to every `*` line in `.github/CODEOWNERS`
      and to the roles table above.
- [ ] Second maintainer granted write access; onboarding date recorded
      here.

## Onboarding a second maintainer

1. Grant write access on the repository.
2. Add the handle to all `*` lines in `.github/CODEOWNERS` and to the
   roles table in this file.
3. The next release is co-signed and the rotation starts with the new
   maintainer as first signer.
