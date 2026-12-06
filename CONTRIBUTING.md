# Contributing

Contributions are welcome through pull requests to `main`. Nobody pushes to `main` directly.

## Contributor License Agreement

Before a pull request can be merged, its author signs the Contributor License Agreement
(`CLA.md`). The CLA check comments on your first pull request with a link; you sign by logging in
with GitHub, once, and the check passes. The agreement lets the project keep its license choices
open, for example to offer the server under another license later. You keep the copyright in
your work.

## Before you open a pull request

- Discuss a new API, wire frame, file format or larger design in an issue first.
- Follow the code conventions in `CLAUDE.md` ("Code Conventions") and format with `clang-format`
  (`.clang-format`).
- Start every new source file with its license tag, as the files next to it do:
  `/* SPDX-License-Identifier: AGPL-3.0-only */`, or `Apache-2.0` in the folders that
  `LICENSING.md` lists. The `license_map` test checks it.
- Add tests, and run the tests your change touches, the sanitizer build (`-DRR_SANITIZE=ON`) and,
  for threaded code, the ThreadSanitizer build.
- A change that a client can see adds an entry to `CLIENT-CHANGES.md`.
- Keep a pull request to one change. A commit subject line is at most 50 characters.
