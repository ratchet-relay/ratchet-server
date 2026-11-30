# Ratchet Relay Server Code Generation and Review Guidance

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








