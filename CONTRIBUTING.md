# Contributing

Contributions are welcome through pull requests to `main`. Nobody pushes to `main` directly.

## Contributor License Agreement

Before a pull request can be merged, its author signs the Contributor License Agreement
(`CLA.md`). The CLA check comments on your first pull request with a link; you sign by logging in
with GitHub, once, and the check passes. The agreement lets the project keep its license choices
open, for example to offer the server under another license later. You keep the copyright in
your work.

## Checks

Every push to a pull request builds on Linux (GCC, GCC with ASan and UBSan, GCC with TSan, Clang),
runs the tests without the label `slow`, checks the formatting of every file and runs clang-tidy
on the lines it changes. macOS is for local development only: it is built every night, not on a
pull request. A new push cancels the run still in progress. When you merge,
the merge queue runs the full test suite on the merged result before `main` moves. A change that
touches only documentation (`*.md`, `docs/`, `LICENSE*`) or `.github/` skips the builds and
tests: the checks still report and pass.

## Before you open a pull request

- Discuss a new API, wire frame, file format or larger design in an issue first.
- Follow the code conventions in `CLAUDE.md` ("Code Conventions") and format with clang-format
  23.1.5, the version CI checks: `pipx install clang-format==23.1.5`. Other versions format
  differently.
- Start every new source file with its license tag, as the files next to it do:
  `/* SPDX-License-Identifier: AGPL-3.0-only */`, or `Apache-2.0` in the folders that
  `LICENSING.md` lists. The `license_map` test checks it.
- Add tests, and run the tests your change touches, the sanitizer build (`-DRR_SANITIZE=ON`) and,
  for threaded code, the ThreadSanitizer build.
- Configure every build that runs tests with `-DRR_TEST_HOOKS=ON`. It is off by default so that a
  production build has no test-only code, and most server tests are not built without it. Put a
  test-only switch of the server behind `#ifdef RR_TEST_HOOKS`.
- A change that a client can see adds an entry to `CLIENT-CHANGES.md`.
- Keep a pull request to one change. A commit subject line is at most 50 characters.
