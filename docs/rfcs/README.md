# RFC — Request for Comments

RFCs are design documents that capture important architectural decisions,
feature proposals, and technical specifications for CORM.

Anyone may write an RFC. The goal is to give the community a transparent
venue for discussing non-trivial changes before code is written.

## Quick Start

1. **Copy** the template: `cp docs/rfcs/0000/template.md docs/rfcs/NNNN-title.md`
2. **Fill in** all sections — be concise but thorough
3. **Open a PR** with the new RFC file
4. **Discuss** — status advances as consensus forms
5. **Accept** — merge when the design is agreed upon

## RFC Lifecycle

```
┌──────────┐     ┌─────────┐     ┌──────────┐     ┌──────────┐     ┌──────────┐
│  Draft   │ →   │ Review  │ →   │ Accepted │ →   │  Implemented  │ →  │ Superseded │
└──────────┘     └─────────┘     └──────────┘     └─────────────┘     └──────────┘
   Start writing    Community      Design agreed  RFC is referenced   New RFC
                    review         in codebase    by source docs      replaces this
```

| Status   | Meaning |
|----------|---------|
| **Draft**   | Work in progress. Not yet ready for broad review. |
| **Review**  | Ready for community feedback. Awaiting consensus. |
| **Accepted** | Design approved. Implementation may proceed. |
| **Implemented** | Merged into codebase. Referenced by source/docs. |
| **Superseded** | Replaced by a later RFC. See `See Also`. |
| **Rejected** | Design rejected. No implementation. |

## When to Write an RFC

**Write an RFC when:**
- Proposing a new public API surface
- Changing ABI-compatible interfaces (e.g., `corm_t`, `corm_query_t` layout)
- Adding a new backend driver or major subsystem
- Making significant performance or architectural changes
- Introducing new configuration options that affect core behavior

**Do NOT write an RFC when:**
- Fixing a bug
- Adding tests or documentation
- Refactoring existing code without API change
- One-line improvements or style changes

## RFC Format

See [docs/rfcs/0000/template.md](0000/template.md) for the standard template.

Key sections:
- **Status** — current lifecycle state
- **Motivation** — why this change is needed
- **Design** — the proposed solution, with code if applicable
- **Drawbacks** — what we lose by doing this
- **Alternatives** — other approaches considered and why they were rejected

## Reference

- [0001-memory-arena.md](0001-memory-arena.md) — Arena, pool, and slab allocators
- [0002-expression-tree.md](0002-expression-tree.md) — Expression AST for query building
- [0003-schema-metadata.md](0003-schema-metadata.md) — JSON/proto/OpenAPI serialization
