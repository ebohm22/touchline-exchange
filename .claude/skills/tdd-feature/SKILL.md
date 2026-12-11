---
name: tdd-feature
description: Add a feature to the matching engine using strict test-first TDD (red → green → refactor). Use whenever implementing or extending engine behavior — a new order type, a matching rule, a validation, cancellation semantics. Enforces "tests before implementation" for this build.
---

# TDD loop for a matching-engine feature

This build is test-first. No engine behavior is added before a failing test
demands it. Follow these steps in order; do not skip step 1.

## 1. RED — write the test first

- Add `TEST_CASE`(s) to `tests/test_matching_engine.cpp` that pin the exact
  expected behavior: which fills, at which prices (**maker/resting price**),
  which orders remain resting, what `submit_order` returns.
- Only touch the engine through its **public interface** (`submit_order`,
  `cancel_order`, `get_book_snapshot`). Never reach into private members — that
  discipline is what keeps the Phase 2 network wrapper trivial (CLAUDE.md).
- Build and run. Confirm the new test **fails** (or fails to compile because the
  interface doesn't exist yet). A test that passes before you write code is not
  testing what you think. Use the `run-tests` skill.

## 2. GREEN — minimal implementation

- Write the least code in `src/matching_engine.cpp` / `include/exchange/*.hpp`
  that makes the new test pass **without breaking existing tests**.
- Keep the matching loop allocation-light and reference-safe (no dangling
  references into the book after erase — see CLAUDE.md container rules).
- Run the **full** suite (Debug), then the **ASan** preset. Both must be green.

## 3. REFACTOR — clean up under green

- Simplify now that it works. Re-run both presets after each change.
- Check the strict warnings still pass (`-Werror` on the engine target).

## 4. RECORD

- If this feature resolved or created a system-wide decision, update `CLAUDE.md`
  and append to `docs/DECISIONS.md` (use the `record-decision` skill). Include
  the metric: number of test cases now passing.

## Guardrails

- One behavior per test case; name it in plain language.
- Never weaken a test to make it pass. If a test's expectation was wrong, fix the
  expectation and say why.
- If you can't state the expected output of the test by hand, you're not ready to
  implement — go back to the design (plan §2.3 / §2.5).
