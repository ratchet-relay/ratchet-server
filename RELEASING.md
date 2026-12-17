# Releasing

Each minor version has a branch `release/X.Y`, cut from main. Its releases `vX.Y.0`, `vX.Y.1`, ...
are tagged on that branch. Main has no release number: the next one (a minor, or a major) is
chosen only at the cut.

## Versions

`CMakeLists.txt` holds the version and the stage of the branch:

```cmake
project(ratchet_relay VERSION 0.1.0 LANGUAGES C)
set(RR_VERSION_BRANCH_STAGE dev)
```

| Stage | Where | `rrc_version_string()` | Dev flag in `rrc_version()` |
|---|---|---|---|
| `dev` | main | `0.1-dev+<commit>`: grew from the 0.1 line | set |
| `patch-dev` | a release branch | `0.1.0-dev+<commit>`: after 0.1.0 | set |
| `release` | a release build only | `0.1.1` | clear |

No commit says `release`: the release build passes `-DRR_VERSION_STAGE=release` (image.yml does
for a version tag), and only that value is taken. `release.yml` refuses to tag a commit whose
`VERSION` is not the tag's.

## The patch rule for librr_client

A patch release never changes the size or the members of a public struct in `rr_client.h`. A
change to one is the next minor release, also for a security fix: ship it fast, under the number
that says what it is. The rule is for librr_client only, not the server.

The check: at the cut, `tests/client/rr_client.abi` is written on the release branch. It lists
every public struct with its size and members. `ctest client_abi` compares every build with it and
names each struct that changed, is new or is gone; without the file (main) it is skipped. The
`client-abi` job fails a pull request into a release branch that has no such file.

## Fixes on a release branch

Only major fixes go to a release branch: a cherry-pick of the merged commit from main, in a pull
request into `release/X.Y`.

## Cut a minor release X.Y

1. Branch `release/X.Y` from main.
2. On it, in one pull request: set `VERSION X.Y.0` and `RR_VERSION_BRANCH_STAGE patch-dev`, and
   write the struct baseline: `cmake --build build --target client_abi_baseline`, then commit
   `tests/client/rr_client.abi`.
3. Run `release.yml` with version `vX.Y.0` and commit `release/X.Y`.
4. On main: `VERSION X.Y.0`, so main reports `X.Y-dev+<commit>`.

## Release a patch X.Y.Z

1. On `release/X.Y`, in a pull request of its own: `VERSION X.Y.Z`.
2. Run `release.yml` with version `vX.Y.Z` and commit `release/X.Y` right after it merges.

## SDKs

Every SDK uses the same branches. An SDK's minor version equals the server's: SDK X.Y.z needs
librr_client X.Y. SDK patch versions are their own and may carry small SDK-only additions; an SDK
feature waits for the server's next minor. SDK main pins a commit of server main (and matches the
whole version string); an SDK release branch pins `vX.Y.z` tags. The server cuts first, then each
SDK.
