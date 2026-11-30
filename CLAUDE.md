# Ratchet Relay Server Code Generation and Review Guidance (Stolen from RocksDB)

This document provides guidance for generating and reviewing code in the Ratchet Relay Server project. Use this as a reference when writing code with AI assistants or conducting code reviews.

---

## General Best Practices

### Code Quality and Maintainability

**Clarity and Readability:** Write clear, self-documenting code. Use meaningful variable names, add comments for complex logic, and structure code to minimize cognitive load. Avoid clever tricks that sacrifice readability for marginal performance gains unless absolutely necessary.

**Consistent Style:** Follow existing code style conventions. Ratchet Relay uses `.clang-format` for formatting, specific naming conventions, and structural patterns. Deviations from these patterns are frequently flagged in reviews.

**Error Handling:** Ensure robust error handling throughout the codebase. 

### Testing Philosophy

**Comprehensive Coverage:** Every change should include appropriate test coverage. This includes unit tests for isolated functionality, integration tests for component interactions, and stress tests for concurrency and performance validation.

**Edge Cases and Failure Modes:** Tests should explicitly cover edge cases, boundary conditions, and potential failure scenarios. This is especially important for changes affecting core operations, compaction, or recovery logic. 

**Platform-Specific Testing:** Ratchet Relay supports Linux and macOS and compilers (GCC, Clang). Changes should be tested across relevant platforms, particularly when touching platform-specific code or using compiler-specific features.

### Performance Considerations

**⚠️ PERFORMANCE IS CRITICAL:** Ratchet Relay is a high-performance broker where every CPU cycle and memory access matters. When writing code, always evaluate from a performance perspective. This is not optional—performance-aware coding is a fundamental requirement for all contributions.

**Memory Allocation:** Minimize dynamic memory allocations, especially in hot paths. Prefer stack allocation over heap allocation. Reuse buffers when possible. Consider using arena allocators or memory pools for frequent small allocations. Every `malloc` or container resize has a cost.

**CPU Cache Efficiency:** Design data structures and access patterns to be cache-friendly. Keep frequently accessed data together (data locality). Prefer sequential memory access over random access. Be mindful of cache line sizes (CACHE_LINE_SIZE, typically 64 bytes) and avoid false sharing in concurrent code (see CacheAlignedWrapper). Especially when adding new data members, be mindful of ordering within structs and classes to reduce unnecessary padding (special care with bool members) and avoid larger-than-necessary types.

**Loop Optimization:** Look for opportunities to collapse nested loops, reduce loop overhead, and minimize branch mispredictions. Hoist invariant computations out of loops. Consider loop unrolling for tight inner loops. Batch operations when possible to amortize per-operation overhead.

**Branch Prediction:** Minimize unpredictable branches in hot paths. Consider branchless alternatives for simple conditionals. Order switch cases and if-else chains by frequency.

**Memory and Resource Management:** Be mindful of memory allocations, especially in hot paths. Use the `rr_*` memory functions.

### Design Priorities

**Priority order:** Data integrity first. Then efficiency (memory, CPU, I/O).
Then code simplicity. Ratchet Relay is a broker and storage engine: after integrity, efficiency
matters as much as correctness. Judge every data structure and algorithm by
this order.

**Classify the path before choosing a design:**
- **Data path** (per message, per block or per segment: reads, writes, flush,
  compaction input/output): ask whether the design is the most efficient one
  possible (fewest bytes per entry, fewest allocations, fewest I/Os, least
  work under locks). Efficiency beats simplicity here.
- **Background work** (cleanup, census or statistics
  rebuilds): latency does not matter (it may start later or run slower), but
  CPU, memory, I/O and write amplification must stay as low as possible.
  Prefer slower-but-cheaper over fast-but-costly.

**Measure before choosing, and let numbers decide:** Compare candidate designs
with benchmark tools (warm and cold, direct I/O for cold reads) or
with exact counts (bytes per entry, allocations, I/Os). Drop a design the
numbers reject, even if it is already written; revert an optimization that
shows no measurable gain. Label estimates as estimates; never state them as
measured.

**Bounded, accounted memory:** Every new in-memory structure needs a stated
size per entry and a bound at realistic scale. Large or data-dependent buffers
should be charged to the block cache (or another existing memory budget), not
left uncharged.

**Feature-off cost is zero:** Users who do not enable a feature or extension must not pay
for it. Gate new bookkeeping on the feature (or on its
persisted format marker), and list anything that remains under "Changes
visible to existing users" in the diff summary.

**Fail loudly, never skip silently:** A rare path may be slow if it is correct
and reports errors. Never silently ignore a message, a reference or an
unexpected state. A retry loop must separate retryable conditions (stale
input, transient I/O) from permanent ones (unresolvable metadata, missing
file): permanent conditions return an error (for background jobs, a background
error) instead of retrying forever.

**Data-loss contracts are explicit:** Recovery modes have contracts users rely
on (for example, best-efforts recovery yields a consistent point-in-time
state). Do not add silent data loss to an existing mode. Accepting data loss
(for example, dropping references to a lost blob file) must be an explicit
user action through a dedicated API or option, and must never be triggered
automatically by an error that could be transient.

**Prefer supporting over rejecting:** When two features interact, prefer making
the combination work if the change is moderate; reject the combination only
when support is very large or unsafe, and document why.

### API Design, Protocol and Compatibility

**Backwards Compatibility:** Ratchet Relay maintains strong backwards compatibility guarantees. Breaking changes are rare and require extensive justification. When deprecating features, follow the project's deprecation policy (typically spanning multiple releases).

**Behavioral Compatibility:** Behavior changes are human judgment calls that must be intentional, well-documented (including release notes), and well researched for potential downstream production impact. Agents and reviewers must call out potential gaps, ambiguity, or adverse impacts in intentionality, documentation, and production impact. For an existing accepted input—including an undocumented, discouraged, or historically ignored value—the analysis should compare old and new observable behavior, including performance and resource impact, identify known direct callers and stored configurations, and add or update regression coverage as appropriate.

**File Format and Protocol Changes:** For formats with a version number, show a new
feature with a version bump, not with an extra field or flag bit. 

**API Consistency:** New APIs should be consistent with existing patterns. Use similar naming conventions, parameter ordering, and return types.

---

## Component-Specific Guidance

---

## Code Review Checklist

When reviewing Ratchet Relay code (or preparing code for review), use this checklist:

- [ ] Is each behavior owned by the right layer? High-level policy should live at 
- the caller/policy layer, while lower layers should expose generic mechanisms.
- [ ] Do comments and names describe local contracts rather than leaking a
  specific caller's rationale into reusable APIs? Generic code should not need to
  know about one current use case unless the API itself is intentionally
  use-case-specific.
- [ ] Does each flag or parameter control one coherent behavior? If one boolean
  starts implying ownership, cache policy, I/O mode, prefetching, and caller
  identity, split it into explicit flags or an options struct.
- [ ] Could a future caller use this lower-level API without accidentally
  inheriting assumptions from compaction, backup, user reads, or a particular
  segment format? If not, tighten the contract with assertions, clearer names, or
  a narrower API.

### Correctness
- [ ] Does the change preserve topic semantics?
- [ ] Are all error cases handled appropriately?
- [ ] Is the change thread-safe? Are synchronization primitives used correctly?
- [ ] Are there any potential data races or deadlocks?

### Testing
- [ ] Does the change include appropriate test coverage?
- [ ] Are edge cases and failure modes tested?
- [ ] Have the tests been run on all supported platforms?
- [ ] Are stress tests passing?

### Performance
- [ ] Are there benchmark results for performance-sensitive changes?
- [ ] Does the change avoid unnecessary allocations or copies?
- [ ] Are hot paths optimized appropriately?

### API and Compatibility
- [ ] Is the change backwards compatible?
- [ ] Are new APIs consistent with existing patterns?
- [ ] Is the public API documented?
- [ ] Are deprecated features handled according to policy?

### Code Quality
- [ ] Does the code follow Ratchet Relay's style conventions?
- [ ] Is the code clear and maintainable?
- [ ] Are comments and documentation sufficient?
- [ ] Are there any code smells or anti-patterns?

---

## Common Review Feedback Patterns

The following patterns emerged as frequent sources of review feedback:

1. **Test Coverage:** Reviewers frequently request additional tests for edge cases, platform-specific behavior, and failure modes. Complex changes require comprehensive test coverage including unit tests, integration tests, and stress tests.

2. **Error Handling:** Avoid silent failures and provide clear error messages that include context about what failed and why.

3. **API Design:** New APIs should be consistent with existing patterns. Use descriptive names that follow established conventions. Avoid breaking changes without strong justification and a clear deprecation plan.

4. **Documentation:** Public APIs must be documented with usage examples and notes on thread safety, performance characteristics, and compatibility considerations. Complex internal logic should also be well-commented.

5. **Performance:** Performance-sensitive changes require benchmark results to validate improvements. Avoid premature optimization that adds complexity without measurable benefit.

6. **Concurrency:** Thread safety is critical. Document synchronization assumptions clearly. Use appropriate memory ordering semantics. Consider potential race conditions and deadlocks.

7. **Code Style:** Follow existing conventions for naming, formatting, and structure. Use `.clang-format` for consistent formatting.

8. **Backwards Compatibility:** Ratchet Relay maintains strong compatibility guarantees. Breaking changes require extensive justification. When deprecating features, provide migration guidance and maintain support across multiple releases.

9. **Platform Compatibility:** Ensure changes work correctly on Linux and macOS and with all supported compilers (GCC, Clang).






