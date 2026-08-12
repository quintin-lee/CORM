# RFC Template

Use this template when creating a new RFC.

## Metadata

| Field      | Value                    |
|------------|--------------------------|
| **Number** | NNNN                     |
| **Title**  | Short descriptive title  |
| **Author** | Your name <email>        |
| **Status** | Draft                    |
| **Created**| YYYY-MM-DD               |
| **Updated** | YYYY-MM-DD              |

## Summary

One paragraph (3-5 sentences) describing the proposal and its motivation.

## Motivation

What problem does this solve? Why is it needed now? What are the pain points?

## Design

### Proposed Solution

Describe the design in detail. Include:
- API changes (code snippets, signatures)
- Data structures (struct definitions, layouts)
- Algorithm descriptions
- Interaction with existing systems

### Public API Surface

List all new or changed public functions/macros/types:

```c
// Example:
extern corm_expr_t* corm_expr_eq(corm_expr_t*, corm_expr_t*);
```

### Backwards Compatibility

How does this affect existing code? What breaks? What needs migration?

## Alternatives Considered

| Alternative | Pros | Cons | Why Rejected |
|-------------|------|------|--------------|
| Option A    | ...  | ...  | ...          |
| Option B    | ...  | ...  | ...          |

## Drawbacks

What are the costs of this change?
- API complexity
- Maintenance burden
- Performance impact
- Learnability

## Reference Implementation

Link to PR or branch with the implementation.

## Related

- RFC NNNN: [Title](../NNNN-title.md)
- Issue #NNN on GitHub
- Discussion link
