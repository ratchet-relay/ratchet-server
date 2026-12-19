# Ratchet Relay Server Code Generation and Review Guidance 

First, this document is influenced by RocksDB's CLAUDE.md

This document provides guidance for generating and reviewing code in the Ratchet Relay Server project. Use this as a reference when writing code with AI assistants or conducting code reviews.

---

## Working Rules

- Never run `git commit` or `git push`. The owner commits. Give ONE commit message per batch of work, not one per slice.
- A commit subject line is at most 50 characters. A blank line follows it, then the body.
- A body line is at most 72 characters (wrap longer lines). The body has no limit on length.
- Never run the full `ctest`. Run single tests with `ctest -R <name>`. The owner runs the full suite.
- Cut work into small slices that fit one short session.
- For a new API, wire frame, format or design, state the plan and get a yes before you build it. Take the first or recommended option for anything already decided.
- When a safety check, limit or guard is disabled for a mutation test, say so before and after.
- A change that a client can see adds an entry to `CLIENT-CHANGES.md` in the same commit: a client frame, error code or limit in `include/ratchet/net/protocol.h`, a function, struct or constant in `include/ratchet/client/rr_client.h`, or the behavior of an existing client request. The entry header names the pull request as `PR <n>`, never the commit.
- Run these gates on every change: `clang-format` on the changed files, `clang-tidy -p build`, a `build-san` run (ASan and UBSan), a `build-tsan` run for threaded code, and a mutation check on each rule that guards something.

---

## General Best Practices

### Code Quality and Maintainability

**Clarity and Readability:** Write clear, self-documenting code. Use meaningful variable names and structure code to minimize cognitive load. Comment only a constraint the code cannot show, in one line. Never write about the change itself. Avoid clever tricks that sacrifice readability for marginal performance gains unless absolutely necessary.

**Consistent Style:** Follow existing code style conventions. Ratchet Relay uses `.clang-format` for formatting, specific naming conventions, and structural patterns. Deviations from these patterns are frequently flagged in reviews.

**Error Handling:** Ensure robust error handling throughout the codebase. 

### Testing Philosophy

**Comprehensive Coverage:** Every change should include appropriate test coverage. This includes unit tests for isolated functionality, integration tests for component interactions, and crash-recovery, fault-injection, fuzz and sanitizer runs for the paths that need them.

**Edge Cases and Failure Modes:** Tests should explicitly cover edge cases, boundary conditions, and potential failure scenarios. This is especially important for changes affecting the log, the apply step, checkpoint and recovery, segment roll and retention, and log compaction.

**Platform-Specific Testing:** Ratchet Relay supports Linux, with GCC and Clang. macOS is for local development only: the full suite and the release run on Linux only. `macos.yml` builds macOS and runs a short platform check (the `tests/platform/` tests, client tests and a few one-node server cases) every night and on pull requests that touch platform code; it never gates a merge. Keep macOS building, and test a change on it when it touches platform-specific code (`src/platform/`, kqueue) or compiler-specific features.

### Performance Considerations

**Measure, then decide:** Ratchet Relay is a high-performance broker, so evaluate every data-path change from a performance perspective. A tip in this section yields to a measurement: compare candidate designs with benchmark tools or with exact counts (bytes per entry, allocations, I/Os), and revert an optimization that shows no measurable gain. Label estimates as estimates; never state them as measured.

**Memory Allocation:** Minimize dynamic memory allocations, especially in hot paths. Allocate only with the `rr_*` memory functions (`rr_alloc`, `rr_zalloc`, `rr_realloc`, `RR_NEW`, `rr_free`). Prefer stack allocation over heap allocation. Reuse buffers when possible. Use `rr_pool_t` or `rr_arena_t` for frequent small allocations. Every `rr_alloc` or `rr_realloc` has a cost.

**CPU Cache Efficiency:** Design data structures and access patterns to be cache-friendly. Keep frequently accessed data together (data locality). Prefer sequential memory access over random access. Pad shared per-thread data to `RR_CACHELINE` (64 bytes) to avoid false sharing. When you add a member to a struct, mind the order to reduce padding (special care with `bool` members) and avoid larger-than-necessary types.

**Loop Optimization:** When a profile shows a hot loop, look for opportunities to collapse nested loops, hoist invariant computations, reduce loop overhead and batch operations to amortize per-operation cost.

**Branch Prediction:** In hot paths, minimize unpredictable branches. Consider branchless alternatives for simple conditionals. Order switch cases and if-else chains by frequency.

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

**Bounded, accounted memory:** Every new in-memory structure needs a stated
size per entry and a bound at realistic scale. Large or data-dependent buffers
should be charged to the memory budget of their subsystem (`max_allocated_memory`,
`max_extension_memory` or a per-tag limit), not left uncharged.

**Feature-off cost is zero:** Users who do not enable a feature or extension must not pay
for it. Gate new bookkeeping on the feature (or on its
persisted format marker).

**Fail loudly, never skip silently:** A rare path may be slow if it is correct
and reports errors. Never silently ignore a message, a reference or an
unexpected state. A retry loop must separate retryable conditions (stale
input, transient I/O) from permanent ones (unresolvable metadata, missing
file): permanent conditions return an error (for background jobs, a background
error) instead of retrying forever.

**Data-loss contracts are explicit:** Recovery modes (log replay, checkpoint
restore, segment recovery) have contracts users rely on (for example, replay
yields the last committed state). Do not add silent data loss to an existing
mode. Accepting data loss (for example, dropping a corrupt segment or a lost log
tail) must be an explicit admin action through a dedicated tool or option, and
must never be triggered automatically by an error that could be transient.

**Prefer supporting over rejecting:** When two features interact, prefer making
the combination work if the change is moderate; reject the combination only
when support is very large or unsafe, and document why. This applies to
interacting features only. Input validation, schema checks and extension
failures fail closed.

### API Design, Protocol and Compatibility

**Backwards Compatibility:** From 0.1, Ratchet Relay maintains strong backwards compatibility guarantees. Breaking changes are rare and require extensive justification. When deprecating features, follow the project's deprecation policy (typically spanning multiple releases).

**Behavioral Compatibility:** Behavior changes are human judgment calls that must be intentional, well-documented (in the commit message), and well researched for potential downstream production impact. Agents and reviewers must call out potential gaps, ambiguity, or adverse impacts in intentionality, documentation, and production impact. For an existing accepted input—including an undocumented, discouraged, or historically ignored value—the analysis should compare old and new observable behavior, including performance and resource impact, identify known direct callers and stored configurations, and add or update regression coverage as appropriate.

**Versions:** Until 0.1.0 every version stays at 1: file formats, the wire protocol and the extension interface (`RR_EXT_ABI_VERSION`). No bumps and no old-layout decoders.

**Standards and Their Limits:** When Ratchet Relay implements or accepts an external standard (SPIFFE, X.509, Protobuf, TLS, and so on), it supports the standard's limits, or it states loudly where it supports less. A size, depth or feature limit that is tighter than the standard is a deliberate choice, never a default that nobody checked. For every such limit:
- Give the standard's own limit in the comment next to the constant, and say why ours is lower.
- Name the limit in the user-facing text: `conf/rr.conf` comments, tool usage and the error message that rejects the input. The error shows the limit and the value.
- List it in the design file of the subsystem, as a "Limits against the standard" entry.
- Never pick a limit as a guess and leave it unmarked. A guess is labeled as a guess where it is defined.
- A limit from a standard (for example a 2048-byte SPIFFE ID) is one constant, shared by every layer that carries the value: config, wire, log, checkpoint and ACL. Layers must not disagree.

Example: `rr_protobuf` supports a strict subset of Protobuf. It accepts proto3 only, refuses `weak` imports, limits nesting depth to 16, limits a bundle to 32 files and 256 KB, and refuses enum aliases. Each of these is a restriction of the standard. Each is documented where the extension is described, and a schema that breaks one is refused with an error that names the rule.

**API Consistency:** New APIs should be consistent with existing patterns. Use similar naming conventions, parameter ordering, and return types.

---

## Code Conventions

### Environment and build

- Build out of source: `cmake -B build -DRR_TEST_HOOKS=ON && cmake --build build && ctest --test-dir build`. Never build in the source tree.
- `RR_TEST_HOOKS` is off by default, so a production build has no test-only code. Every build that runs tests sets `-DRR_TEST_HOOKS=ON`: without it most server tests are not built. Never install a build that has it on.
- A test-only switch, function or field of the server goes behind `#ifdef RR_TEST_HOOKS`. A test that needs one is built only when `RR_TEST_HOOKS` is on.
- On macOS, if the default SDK fails to link, configure with `-DCMAKE_OSX_SYSROOT=<an older SDK>`.
- OpenSSL 3.5 to 3.x is required; configure refuses 4.x until CI tests it. Use no API that exists only before 3.5.
- Sanitizer build: `cmake -B build-san -DRR_TEST_HOOKS=ON -DRR_SANITIZE=ON`, then build and run the tests. TSan: `cmake -B build-tsan -DRR_TEST_HOOKS=ON -DCMAKE_C_FLAGS="-fsanitize=thread -g" -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"`, then run the threaded tests. Run `cmake -B <dir>` again when a test target is new.
- After an edit, check that the build finished with no errors before you trust `ctest`: a failed build leaves the old test binary, which still passes. A restored file can keep an old timestamp and skip its rebuild: `touch` it.
- Tests that use `testdata/` run in their build folder (`ctest` does this). A test that makes throwaway certificates writes them to `testdata/` as `.crt` and `.key`. `RR_TEST_KEEP=1` keeps their files.
- A cluster test ticks its servers by hand: wait with `tick_for(ms)`, never a plain sleep. Its nodes share one process, so the extension hook table (a global) is the same on every node.
- A cluster case that depends on a server timer calls `hold_clock()` first: each step then moves the server clock by 1 ms, so a slow runner cannot fire the timer early. Add the case to the `real_clock` label in `tests/server/CMakeLists.txt`. `RR_TEST_REAL_CLOCK=1` runs such a case on the real clock (the nightly `real-clock.yml` does), and `RR_TEST_STALL=<ms>,<seed>[,<every>]` makes the test thread stall at seeded random steps.
- Do not run `clang-format` on `include/net/protocol.h`: it breaks the frame comment block.

### Layout

- One folder per module. Public headers are in `include/<module>/`. Sources and private headers are in `src/<module>/`. Tests are in `tests/<module>/`. Each module has its own `CMakeLists.txt` and one static library, `rr_<module>`, with an explicit file list (no globbing).
- Bash scripts live in `tools/`. New code folders go under `src/` and install to `bin/`.
- A shipped extension lives in `src/extension/<name>/` and its tests in `tests/ext_<name>/`.
- Include a public header as `<module>/name.h`. Include only the headers you use. There is no catch-all header.
- Keep each `.c` file on one concern. All its public functions share one prefix, as in `rr_segment_append_*` in `segment_append.c`. Prefer more small files to a large one. There is no size limit.
- A private header is `src/<module>/<module>_<name>_internal.h`. Only files in the same folder include it.
- Modules, lowest layer first: `core`, `platform`, `crypto`, `format`, `storage`, `schema`, `consensus`, `txn`, `meta`, `delivery`, `net`, `abi`, `server`. A module includes and links only the modules in its rule in `tests/checks/check_layering.cmake`. A new module needs a rule there.
- Checks that run in `ctest`: `no_raw_alloc`, `layering`, `private_headers`, `raft_include` (only `src/consensus/` includes `raft.h`), `license_map`, `server_clock_use` (in `src/server`, only the files listed in the check read `rr_clock_monotonic_us`) and `client_globals` (in `src/client`, every variable at file scope and every `static` one is const).
- Every source file starts with its license tag (`/* SPDX-License-Identifier: AGPL-3.0-only */`, or `Apache-2.0` for the files `LICENSING.md` lists; `#` comments in CMake and shell files, after a shebang). Code compiled into `rr_client` is Apache-2.0, and an Apache-2.0 file includes only Apache-2.0 files.
- `third_party/` is vendored code. It does not follow our style rules and builds without `-Werror`.
- Admin tools have singular names: `rr_topic`, `rr_acl`, `rr_certgen`. File extensions: `.prt` partitions, `.idx` id index, `.bin` txlog, `.mta` meta.

### Language level

- The code is ISO C11. CMake sets `C_STANDARD 11` and `C_EXTENSIONS OFF`, so the flag is `-std=c11`.
- Do not use GNU extensions without a fallback. Allowed: `__builtin_*` behind `#if defined(__GNUC__)` with a portable `#else`. See `rr_log2_u64`.
- Do not use C23 features. Do not use VLAs (`-Wvla`).
- Use these C11 features: `_Atomic`, `<stdatomic.h>`, `_Alignas`, `_Static_assert`, `<stdint.h>`, `<stdbool.h>`.
- The build fails if `__STDC_NO_ATOMICS__` is defined.

### What C11 does not cover

C11 has no files with `fsync`, no sockets, no event loops, and no portable threads.
`<threads.h>` is optional and macOS does not provide it.
The server uses POSIX.1-2008 for these. The build defines `_POSIX_C_SOURCE=200809L`.

| Need | Interface | Where |
|------|-----------|-------|
| Threads, mutexes, condition variables | pthreads | `src/platform/` wrappers |
| Files, `fsync`, `fallocate`, `pwrite` | POSIX | `src/platform/` wrappers |
| Event loop | epoll (Linux), kqueue (macOS) | `src/platform/evloop*.c` |
| TLS, AES-GCM | OpenSSL 3.5 LTS to 3.x | `src/crypto/`, `src/net/` only |

- Call platform interfaces only from `src/platform/`. Other modules use the `rr_` wrappers.
- Call OpenSSL only from the crypto and net modules.
- Put every Linux-only call (`epoll`, `eventfd`, `fallocate`) behind `#ifdef __linux__` in `src/platform/`.

### Naming

- Public names start with `rr_`. Types end with `_t`. Macros are `RR_UPPER_CASE`.
- Functions: `rr_<module>_<verb>`. Example: `rr_segment_append_batch`.
- Static functions have no prefix.
- Header guards: `RR_<NAME>_H`.

### Style

- Format with `clang-format` 23.1.5 (`.clang-format`), the version CI pins (`pipx install clang-format==23.1.5`); other versions format differently. 100-column limit.
- Brace style is K&R. The opening brace of a control statement (`if`, `else`, `for`, `while`, `switch`, `do`) goes on the same line. The opening brace of a function definition goes on a new line. `else` follows the closing brace on the same line.
- Indent with tabs. A tab displays as 4 spaces. Do not indent with spaces. Align continuation lines with tabs for the indent and spaces for the remainder.
- Start every preprocessor directive (`#if`, `#ifdef`, `#ifndef`, `#else`, `#endif`, `#define`, `#include`) at column one. Do not indent directives.
- Put a blank line before and after every logical statement (`if`, `else`, `for`, `while`, `do`, `switch`) unless the statement is the first or last line of its block. `clang-format` cannot enforce this rule, so check it in review.
- Indent a `case` label one level inside its `switch`, and the statements of a case one more level. `.clang-format` enforces it (`IndentCaseLabels`).
- Always use braces on `if`, `else`, `for`, `while`.
- Put a space after a cast: `(char *) name`, not `(char *)name`. `.clang-format` enforces it (`SpaceAfterCStyleCast`).
- Declare variables at first use. Declare loop counters in the `for` statement.
- Use fixed-width integer types for on-disk and wire data. Use `size_t` for sizes and counts in memory.
- Mark internal functions and file-scope data `static`.
- Mark pointer parameters `const` when the function does not write through them.
- Mark an unused parameter with `RR_UNUSED(x);`. Do not write `(void)x;`.

### Errors and resources

- A function that can fail returns `rr_status_t`. Return results through out-parameters.
- Do not ignore a return value. Handle it or pass it up.
- Check every allocation, system call, and OpenSSL call.
- The function that allocates a resource has a matching `_close` or `_destroy` function.
- Use one `goto cleanup` exit per function when it owns more than one resource.
- Do not call `exit` or `abort` in library code. Use `RR_ASSERT` only for broken invariants.
- Error messages for clients are generic. Do not send paths, stack data, or key material.

### Memory

- Allocate heap memory only with `rr_alloc`, `rr_zalloc`, `rr_realloc`, and `RR_NEW` from `core/mem.h`. Release it with `rr_free`.
- Do not call `malloc`, `calloc`, `realloc`, `free`, or `strdup` outside `src/core/mem.c`. The `no_raw_alloc` test fails the build if you do.
- Pick the `rr_mem_tag_t` of the owning subsystem for every allocation. Add a new tag when a new subsystem needs one.
- Every allocation can fail on the limit. Check for `NULL` and return `RR_ERR_NOMEM`.
- Two memory settings exist, in `[server]`: `max_allocated_memory` and `max_extension_memory`. `rrd` sets `rr_mem_set_limit(total - pool)` and `rr_mem_set_tag_limit(RR_MEM_EXT, pool)`: the `RR_MEM_EXT` tag is not in the global counter. Other subsystems may add their own tag limits later. The library default is 0, unlimited, so tests are not limited.
- On the hot path, do not call `rr_alloc` per object. Use `rr_pool_t` for fixed-size objects and `rr_arena_t` for data with one lifetime.
- A pool or arena has one owner thread. Other threads return pool slots with `rr_pool_put_remote`.
- Give every pool and arena a maximum size. A full pool returns `NULL`. The caller returns `RR_ERR_NOMEM`.
- Memory returned by OpenSSL is not tracked. Free it with `OPENSSL_free`. Budget for it in the memory settings of the subsystem that owns it.
- Allocate on the write path at startup, not per message. Use pools and ring buffers.
- Every pool limit is a setting of the subsystem that owns the pool.
- Zero key material with `OPENSSL_cleanse` before freeing it.

### Concurrency

- Each piece of mutable data has one owner thread. Document the owner in the header.
- Share data between threads with SPSC ring buffers or atomics. Avoid locks on the write path.
- Use `memory_order_relaxed` only for statistics. Use release and acquire for published state.
- TSan on macOS does not report a memory-order bug (a handoff with relaxed instead of release and acquire), so a Mac TSan pass does not cover memory order. Check each release/acquire pair in review, and when you add or change one, run `tools/test_tsan_order.sh` on Linux (the `TSan memory order` workflow; add a mutant of the new pair to the script and its file to the workflow's `pull_request` paths). On Linux the `tsan_canary` test checks that TSan still reports such a bug.
- Pad shared per-thread data to `RR_CACHELINE`.
- `librr_client` starts no thread and keeps no mutable global state: no variable at file scope and no `static` variable in `src/client` unless it is const. Connections and consumers on different threads share nothing, and one of them may move between threads.

### On-disk and wire formats

- All integers are little-endian. Encode and decode with explicit byte shifts. Do not cast structs to bytes.
- Every file and frame has a version and a CRC32C.
- Add `_Static_assert` for any size or layout that a format depends on.
- Every raw network protocol constant goes in `include/net/protocol.h`: versions, sizes, markers, frame types, error codes and later client frame types and limits. The file has no includes and no derived values. A value that combines constants lives in `net/frame.h`. Never define a wire constant in another file.

### Security

- No hardcoded secrets. Keys come from files or a secret manager.
- Reject MD5, SHA-1, DES, and 3DES. Use AES-256-GCM. Use TLS 1.3. Allow TLS 1.2 only by explicit exception.
- Validate all input from the network and from disk. Check lengths before you read or allocate.
- Do not put payloads, keys, or personal data in logs.

### Logging

- Use `RR_LOG_TRACE`, `RR_LOG_DEBUG`, `RR_LOG_INFO`, `RR_LOG_WARN` and `RR_LOG_ERROR` from `core/log.h`. Each line is `[UTC time][LEVEL][file:line] - message`, with the level padded to 5 characters.
- The level comes from `[logging] level` in `rr.conf` (`trace`, `debug`, `info`, `warn`, `error`). The macros skip their arguments when the level is off, so trace calls on a hot path are cheap.
- `[logging] format` is `text` (default) or `json` (one object per line: `timestamp`, `status`, `logger`, `message`). Set it with `rr_log_set_format`.
- Never log payloads, keys, personal data or header values. Log status codes and ids.
- A failure that a setting can cause names the setting and shows its value, as `(txlog_dir = /var/rr/txlog)`. This holds for log lines and for config errors. Never show a key, a secret or a payload this way: a path is fine, key bytes are not.
- Use `error` for a failure that stops work or loses durability, `warn` for a rejected request or a degraded state, `info` for lifecycle events, `debug` for detail an operator may want, and `trace` for per-batch and per-message detail.

### Configuration settings

- A new setting needs five things: a field in `config/config.h`, a default in `config_defaults.c`, a key in `config_keys.c`, a range check in `config_validate.c`, and a test in `tests/config/test_config.c`.
- Add it to `conf/rr.conf` with a comment above it. Keep every example line at 100 columns or less. Put one blank line between a `key = value` line and the next comment, and two blank lines before each new section.
- Units in settings are `KB`, `MB`, `GB` and `TB`, each step 1,024 bytes.

### Command-line tools

- A long option that takes a value accepts `--host=localhost` and `--host localhost`, as `getopt_long` does. A value in the next word that starts with `-` (other than `-` alone) is a usage error that shows the `=` form: `--host --port=1` must not read `--port=1` as the host. Write such a value with `=`: `--value=-5`. An option whose value is optional takes `=` only.
- A short option is one letter after `-`. Its value follows after a space or is attached: `-H localhost` and `-Hlocalhost`. The `-` rule holds here too: `-H -p` is refused, `-H-x` is a value.
- Help text, docs and examples write the `=` form, and show both forms of a flag with a letter: `-H, --host=HOST`. A script passes every value with `=`, since the value is data it does not control.
- A flag with no value works in both forms: `-v` and `--version`. `--` ends option parsing.
- Every tool, bash tools and `rrd` included, has `-h`/`--help` and `-v`/`--version` (prints `<tool> <version>`). Both exit 0. A usage error exits 2.
- Exit codes have one meaning in every tool: 0 done or ok, 1 failed (refused, bad input, local error), 2 usage, 3 no answer, 4 committed but not finished within the wait, 5 dry run (needs `--force`), 6 degraded, 7 unhealthy, 10 skipped. The table is `CLI_EXIT_*` in `src/cli/cli_args.h`; a new code goes there first. Each tool's help lists the codes it gives.
- Reserved letters: `-h` help, `-v` version, `-H` host, `-p` port, `-t` timeout, `-c` cert, `-k` key, `-A` ca, `-s` server-id. A tool does not reuse them for another meaning. A tool that connects to a node takes all seven connection letters.
- C tools parse options only with `cli_getopt` (`src/cli/cli_args.c`), never `getopt` or `getopt_long` themselves, and never by walking `argv`. Bash tools parse only with `rr_getopts` (`tools/cli_common.sh`). The `cli_parser` check fails the build otherwise, and every tool has a row in the CLI behavior test.
- Take each value as the shell gives it. Do not strip or unescape quotes.

### Comments

- Use one comment style in each file: block comments (`/* ... */`) or C99 `//` comments. Do not mix them in one file.
- Comment only a constraint the code cannot show, in one line of 100 characters or fewer.
- Never write about the change itself: no history, no dates, no ticket IDs. Put that in the commit message.
- Never comment a line you did not change.

### Build and checks

- Warnings: `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wstrict-prototypes -Wmissing-prototypes -Wvla -Wcast-qual -Wformat=2`. `RR_WERROR` is on by default.
- CI runs three builds with `RR_TEST_HOOKS=ON`: normal, `RR_SANITIZE=ON` (ASan and UBSan), and a ThreadSanitizer build. A fourth build has `RR_TEST_HOOKS` off, as production does.
- Every module has unit tests under `tests/`. Format code and crash-recovery code also get fuzz or fault-injection tests.
- Run `clang-format` and `clang-tidy` before you hand over a change.

### Dependencies

- Add a dependency only with the owner's approval. Record the reason in the commit message.
- Use the latest stable release of each dependency. Exception: OpenSSL, from the 3.5 LTS release to the newest 3.x; 4.x waits for a CI job.

---

## Component-Specific Guidance

### Log, storage and apply

- There is one log per consensus group, never per topic. The flusher is the only log writer.
- `COMMIT_OK` waits for the log `fsync` only. Segments are not synced before it.
- Each block has its own random 96-bit nonce. Each file and frame carries a version and a CRC32C. Recovery treats a zero tail as the end of the log.
- The apply step assigns the dense per-topic sequence in commit order. Only the broker makes indexes.

### Consensus

- The Raft library in `third_party/raft` is vendored and owned by us. Only `src/consensus/` includes `raft.h`.
- Cluster tests tick servers by hand. A plain sleep ticks nothing and freezes the timers.
- A node that cannot apply an entry must stop apply and stay out of elections. Never skip an entry.

### Server timers

- A timer of the server (an interval, a retry, a deadline, the age of what a peer said) reads `rr_srvclock_us` from `src/server/server_clock_internal.h`, never `rr_clock_monotonic_us`. A test can hold and advance that clock (`rr_server_test_clock_hold`, `rr_server_test_clock_advance`); without `RR_TEST_HOOKS` it is the monotonic clock, at no cost.
- Read `rr_clock_monotonic_us` in `src/server` only for a time that must stay real: how long real work took (the checkpoint budget), whether a thread is alive (a watchdog), a wait for real I/O, or a wait by a thread other than the Raft thread. Say which in a comment.
- Two sites that write and read the same stored time use the same clock.
- The clock never goes back. Compare times as `now - start >= interval`: on unsigned values a step back would fire the timer at once.

### ABI and extension host

- `abi` must not include `storage` or `format`. Pass what it needs through the host table.
- The hook table `rr_ext_hooks_t` only grows at the end. From 0.1.0, a change to a hook signature needs an ABI version bump; until then the ABI version stays 1.
- The ACL and topic tables are safe to read only on the Raft thread. Client-thread handlers run after the Raft thread passed the checks.
- Extension memory is disjoint from the global counter (`RR_MEM_EXT`). An extension allocates only through the host group allocator and never calls `malloc` or `free`. The build-time symbol scan enforces it.

### Extensions

- A hook that can deny a publish runs inline on the Raft thread, so keep it short and measure it on 1 KB, 1 MB and 8 MB messages.
- A failing extension fails closed on that node: publishes to the topic are refused and consume stays open.
- The host never changes data that an extension can see. It builds a new immutable version, pins it for each hook call, swaps it with one atomic store and frees it when the pin count reaches zero.
- A topic that does not enable an extension pays nothing for it.

---

## Code Review Checklist

When reviewing Ratchet Relay code (or preparing code for review), use this checklist:

- [ ] Is each behavior owned by the right layer? High-level policy lives at the caller or policy layer, and lower layers expose generic mechanisms.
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
- [ ] Do the ASan/UBSan and TSan builds pass?

### Performance
- [ ] Are there benchmark results for performance-sensitive changes?
- [ ] Does the change avoid unnecessary allocations or copies?
- [ ] Are hot paths optimized appropriately?

### API and Compatibility
- [ ] Is the change backwards compatible (from 0.1)?
- [ ] Are new APIs consistent with existing patterns?
- [ ] Is the public API documented?
- [ ] Does a change that a client can see have its entry in `CLIENT-CHANGES.md`?
- [ ] Are deprecated features handled according to policy?

### Code Quality
- [ ] Does the code follow Ratchet Relay's style conventions?
- [ ] Is the code clear and maintainable?
- [ ] Are comments limited to constraints the code cannot show?
- [ ] Are there any code smells or anti-patterns?
