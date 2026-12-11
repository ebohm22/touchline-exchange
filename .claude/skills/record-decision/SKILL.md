---
name: record-decision
description: Record an engineering decision for the my-exchange build — append the reasoning/implementation/metrics to docs/DECISIONS.md and, if it is system-wide, reflect the binding rule into CLAUDE.md. Use whenever a non-obvious choice is made (data structure, API shape, semantics, error handling, types).
---

# Record a decision

Two files, two purposes. Keep them in sync.

- **`CLAUDE.md`** — the *binding rule*, stated tersely. What every future session
  must comply with. No prose about alternatives; just the decision.
- **`docs/DECISIONS.md`** — the *full record*: the thinking, the alternatives
  weighed, the implementation chosen, and the result metrics.

## Steps

1. **Append to `docs/DECISIONS.md`** a new entry using this exact template:

```markdown
## D<N> — <short title>

- **Status:** Decided | Superseded by D<M> | Revisit in Phase <n>
- **Date:** <YYYY-MM-DD>
- **Context / problem:** <what forced a choice>
- **Decision:** <the choice, one or two sentences>
- **Alternatives considered:** <options and why each was rejected>
- **Implementation:** <how it is realized in code — files/types/functions>
- **Consequences:** <what this makes easy/hard later, esp. Phase 2+>
- **Metrics / result:** <tests passing, benchmark numbers, or "n/a yet">
- **Deviates from plan:** yes/no <if yes, which section and why>
```

   Use the next free `D<N>` number. Convert any relative date to an absolute one.

2. **If the decision is system-wide** (affects types, the public interface,
   error handling, or a core invariant), add or update the corresponding line in
   `CLAUDE.md` under the right section. The `CLAUDE.md` line should link back:
   `(see docs/DECISIONS.md#d<N>)`.

3. **When a decision changes**, do not delete history: set the old entry's status
   to `Superseded by D<M>` and write a new entry. `CLAUDE.md` always reflects the
   currently-binding rule only.

## When to record

- Any choice that is expensive to reverse once later phases build on it.
- Any deviation from `docs/phase1-matching-engine-plan.md` (always record these).
- Any decision the plan explicitly deferred to you (e.g. market-order behavior on
  insufficient liquidity).

Do **not** record trivial or self-evident choices — the log is for decisions a
future maintainer would otherwise have to reverse-engineer.
