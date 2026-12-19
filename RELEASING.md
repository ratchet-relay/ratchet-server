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
for a version tag), and only that value is taken. The source archive of a release carries the file
`cmake/rr_release_stage`, so plain `cmake` builds it as the release; in a git checkout that file
stops the configure. `release.yml` refuses to tag a commit whose `VERSION` is not the tag's, and
refuses pre-release versions (`v0.2.0-rc.1`): their build would report the same string as the
release.

Everything a build ships shows the text of `rrc_version_string()`: `--version` of `rrd`, `rr_bench`
and every tool (`rrd 0.1-dev+<commit>`), the footer of every man page, and the `version_string`
variable of `librr_client.pc` and `librr_protobuf.pc`. Each build writes the text again when the
commit moves, without a new configure. `Version:` in the pkg-config files and the version of the
RatchetExt CMake package keep the numbers (`0.1.0`): pkg-config and CMake compare them as
versions, and `0.1-dev+<commit>` would fail a `>= 0.1.0` check on main.

## The patch rule for librr_client

A patch release never changes the size or the members of a public struct in `rr_client.h`, and
never changes or removes a function; it may add one. A change to either is the next minor release,
also for a security fix: ship it fast, under the number that says what it is. The rule is for
librr_client only, not the server.

The library file carries the minor while the major is 0, and only the major from 1.0:
`librr_client.so.0.1` (`librr_client.0.1.dylib` on macOS) for every 0.1.x. A program linked
against 0.1 loads a 0.1.x library and no other minor. Main keeps the version of the last cut until
the next one, so a build of main has the same file name as that release line: install a build of
main only where no release is installed. `librr_protobuf` keeps `.so.0`.

The check: at the cut, `tests/client/rr_client.abi` is written on the release branch. It lists
every public struct with its size and members, and every function with its declaration. `ctest
client_abi` compares every build with it and names each struct that changed, is new or is gone,
and each function that changed or is gone; without the file (main) it is skipped. On main,
`ctest client_abi_self` writes a baseline into the build folder and checks against it, so that a
header the check cannot read fails before the cut. The `client-abi` job fails a pull request into
a release branch that has no such file.

## Fixes on a release branch

Only major fixes go to a release branch: a cherry-pick of the merged commit from main, in a pull
request into `release/X.Y`. Cherry-pick with `git cherry-pick -x`: the line it adds names the main
commit, and the release notes show the main pull request beside the branch's.

A fix that a client can see brings its `CLIENT-CHANGES.md` entry along; the `client-changes` check
fails a pull request into a release branch that changes `protocol.h` or `rr_client.h` without one.
The cherry-pick usually conflicts at the top of the list of changes: keep both sides, the entry of
the fix first.

## Cut a minor release X.Y

Run `release.yml` with version `vX.Y.0` and commit `main` (or a main commit). One run:

1. Makes the cut commit on top of that commit: `VERSION X.Y.0`, `RR_VERSION_BRANCH_STAGE
   patch-dev` and the struct baseline `tests/client/rr_client.abi`, built in CI. It creates
   `release/X.Y` there.
2. Runs the full suite on the cut commit and tags it `vX.Y.0`.
3. Publishes everything listed under "What a release publishes".
4. Opens a pull request on main: `VERSION X.Y.0`, so main reports `X.Y-dev+<commit>`, and
   `CLIENT-CHANGES.md` without the entries of the cut. Merge it.

A line is cut once. When the run fails after the cut, use "Re-run failed jobs"; a new run of
`vX.Y.0` reuses `release/X.Y` when it is that cut, and refuses anything else.

## Release a patch X.Y.Z

1. On `release/X.Y`, in a pull request of its own: `VERSION X.Y.Z`.
2. Run `release.yml` with version `vX.Y.Z` and commit `release/X.Y` right after it merges.

## What a release publishes

- The tag `vX.Y.Z`, made by the ratchet-release app after the suite passed.
- The image `ghcr.io/ratchet-relay/ratchet-server:vX.Y.Z` for amd64 and arm64. `latest` moves only
  when this is the highest release, so a 0.1.5 made after 0.2.0 leaves it on 0.2.0.
- The source archive `ratchet-relay-server-X.Y.Z.tar.gz`, built once more from the archive, outside
  git, to check that it reports `X.Y.Z`.
- SPDX 2.3 JSON SBOMs: one per image platform, made by syft from the pushed image (the Debian
  packages in it), and one for the archive, written by `tools/release_sbom.sh` (the server, the
  vendored raft and the OpenSSL range it builds against, which no scanner finds in a C tree).
- The GitHub release with the archive, the SBOMs, `SHA256SUMS` and the notes. Build provenance
  and SBOM attestations for the archive and the image: `gh attestation verify <file or
  oci://image> --repo ratchet-relay/ratchet-server`, with `--predicate-type
  https://spdx.dev/Document/v2.3` for the SBOM.
- A keyless cosign signature of the image index and its platform manifests, for admission
  controllers that check cosign signatures. The signer is `image.yml` on `main`: the notes give the
  `cosign verify` command. cosign 3 writes the signature in the Sigstore bundle format: cosign 3
  verifies it as is, cosign 2.6 or later with `--new-bundle-format`, and an older cosign finds no
  signature. An admission controller must read bundle-format signatures (in Kyverno, the
  `SigstoreBundle` type). A rerun of a failed `publish` job finds the image of its own run (the
  same manifests) and attests and signs it; any other image under the version is refused.
- The page `Release-vX.Y.Z` on the wiki and its row in the wiki page `Releases`.
- The event `ratchet-server-released` with the tag to each client repository.

## Release notes

`tools/release_notes.sh` writes them from git, so nobody keeps a second list:

- Client changes: the `CLIENT-CHANGES.md` entries added since the previous release of the line (for
  `X.Y.0`, the highest earlier release), all of them for the first release. An entry whose header was edited
  is listed again.
- Pull requests: for a patch, each commit since the previous release, with the main pull request it
  was cherry-picked from; for a minor, a link to the comparison with the previous release.

At each cut, main's `CLIENT-CHANGES.md` drops the entries of the cut (step 4 above) and names the
cut as its baseline: they stay in the release notes and on the release branch. Pull requests that
change the release flow run `release.yml` dry, which writes the notes and pushes nothing.

## Rehearse a release

A change to the release flow, and every cut, is rehearsed first in
`ratchet-relay/ratchet-server-rehearsal`: a public copy of this repository made for one rehearsal
and deleted after it. It is public because a private repository on the Free plan has no rulesets,
attestations or wiki. `release.yml` runs there unchanged; `notify-sdk.yml` only prints what it
would send, so no client hears of it. The tool is `build/tools/release_rehearsal` (built, never
installed); it changes nothing but the rehearsal repository, its image package and its entries in
org settings.

Once: gh needs the scopes to push the workflows and to delete what a rehearsal made,
`gh auth refresh -h github.com -s workflow,delete_repo,read:packages,delete:packages`; `up` checks
them first. The app key comes from the org secret `RELEASE_APP_PRIVATE_KEY` (selected
repositories), or from a file each time: `--key-file=FILE`.

1. `release_rehearsal up --commit=<commit>` (default `origin/main`; fetch first). It pushes the
   commit with a banner commit on top as main, copies `RELEASE_APP_ID`, gives the repository the
   app key and disables the scheduled workflows. Then it asks you to add the repository to the
   ratchet-release app and waits for it: the rulesets name the app, and GitHub refuses them before.
   It copies the rulesets.
2. By hand, as `up` prints: create the first wiki page, and link the repository on
   cla-assistant.io.
3. `gh workflow run release.yml --repo ratchet-relay/ratchet-server-rehearsal -f version=v0.1.0
   -f commit=main`, and read the run, the release, the image, the wiki pages and the main pull
   request.
4. `release_rehearsal down --force` deletes everything: the attestations of the release files and
   images, the image package, the repository's entry in the org secret, and the repository with its
   releases, tags, branches, wiki and runs. It then checks that they are gone. Unlink the
   repository on cla-assistant.io. `release_rehearsal status` shows what is left.

Keep a rehearsal short: while the repository is up anyone can see its release and pull its image.
Two things outlive `down`: the entries of the signatures in the public Sigstore log, which is
append-only, and any fork someone made (`down` names them).

## SDKs

Every SDK uses the same branches. An SDK's minor version equals the server's: SDK X.Y.z needs
librr_client X.Y. SDK patch versions are their own and may carry small SDK-only additions; an SDK
feature waits for the server's next minor. SDK main pins a commit of server main (and matches the
whole version string); an SDK release branch pins `vX.Y.z` tags. The server cuts first, then each
SDK.
