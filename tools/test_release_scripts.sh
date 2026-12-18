#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_release_scripts.sh <tools dir> <work dir>
# Checks the release scripts (release_tags, release_notes, release_trim_changes, release_wiki) on a
# throwaway git repository and wiki folder: a main line, a cut, a cherry-pick with -x on the release
# branch and an entry whose header was edited.
set -u

TOOLS=$1
WORK=$2
FAILS=0
URL=https://github.com/example/server

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

expect() {
	if [ "$2" != "$3" ]; then
		fail "$1: expected [$3], got [$2]"
	fi
}

has() {
	if ! grep -qxF -- "$2" <<< "$3"; then
		fail "$1: no line [$2]"
	fi
}

lacks() {
	if grep -qxF -- "$2" <<< "$3"; then
		fail "$1: unexpected line [$2]"
	fi
}

TAGS=$'v0.1.0-rc.1\nv0.1.0\nv0.1.1\nv0.2.0\nv0.10.0\nnot-a-tag'
tags() {
	printf '%s\n' "$TAGS" | bash "$TOOLS/release_tags.sh" "$@"
}

expect "latest 0.1.2 after 0.10.0" "$(tags latest v0.1.2)" false
expect "latest 0.10.1" "$(tags latest v0.10.1)" true
expect "latest 0.11.0" "$(tags latest v0.11.0)" true
expect "latest first release" "$(printf 'v0.1.0-rc.1\n' | bash "$TOOLS/release_tags.sh" latest v0.1.0)" true
expect "previous 0.1.2" "$(tags previous v0.1.2)" v0.1.1
expect "previous 0.2.1" "$(tags previous v0.2.1)" v0.2.0
expect "previous 0.2.0" "$(tags previous v0.2.0)" v0.1.1
expect "previous 0.10.0 (numeric order)" "$(tags previous v0.10.0)" v0.2.0
expect "previous first release" "$(printf 'v0.1.0-rc.1\n' | bash "$TOOLS/release_tags.sh" previous v0.1.0)" ""

bash "$TOOLS/release_tags.sh" latest v0.1.0-rc.2 < /dev/null > /dev/null 2>&1
expect "pre-release refused" $? 2
bash "$TOOLS/release_tags.sh" newest v0.1.0 < /dev/null > /dev/null 2>&1
expect "unknown mode" $? 2

export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
rm -rf "$WORK"
mkdir -p "$WORK"
cd "$WORK" || exit 1
git init -q -b main repo
cd repo || exit 1
git config user.name test
git config user.email test@example.invalid

changes() {
	{
		printf '# Changes\n\n## Baseline\n\n### not an entry\n\n## Changes\n\n'
		for e in "$@"; do
			printf '### %s\n\n- Body of %s.\n\n' "$e" "$e"
		done
	} > CLIENT-CHANGES.md
	git add CLIENT-CHANGES.md
}

changes "B · PR 2" "A · PR 1"
git commit -qm "Start (#1)"
git tag v0.1.0-rc.1
echo first > first.c
git add first.c
git commit -qm "Add a tool (#3)"
changes "C · PR 4" "B · PR 2" "A · PR 1"
git commit -qm "Add a client frame (#4)"
cut=$(git rev-parse HEAD)
git tag v0.1.0
changes "D · PR 5" "C · PR 4" "B · PR 2" "A · PR 1"
echo more > more.c
git add more.c
git commit -qm "#7 Fix the log replay (#5)"
pick_sha=$(git rev-parse HEAD)

git checkout -q -b release/0.1 "$cut"
git cherry-pick -x "$pick_sha" > /dev/null
git commit -q --amend -m "$(git log -1 --format=%B | sed 's/(#5)/(#9)/')"
changes "D · PR 5" "C · PR 4, edited" "B · PR 2" "A · PR 1"
git commit -qm "Bump to 0.1.1 (#10)"
head=$(git rev-parse HEAD)

first=$(bash "$TOOLS/release_notes.sh" v0.1.0 "$cut" "" "$URL" ghcr.io/example/server sha256:aa)
expect "first: exit" $? 0
expect "first: entries" "$(grep -c '^### ' <<< "$first")" 3
has "first: newest entry" "### C · PR 4" "$first"
lacks "first: baseline section" "### not an entry" "$first"
has "first: image" "- Image for linux/amd64 and linux/arm64: \`ghcr.io/example/server:v0.1.0\` (\`sha256:aa\`)" "$first"
has "first: pull requests" "The first release." "$first"
has "first: branch" "Ratchet Relay Server 0.1.0, built from commit ${cut:0:12} on \`release/0.1\`." "$first"
has "first: SBOM files" "- SBOMs (SPDX 2.3 JSON): \`ratchet-relay-server-0.1.0.spdx.json\` for the source, \`ratchet-relay-server-0.1.0-image-amd64.spdx.json\` and \`ratchet-relay-server-0.1.0-image-arm64.spdx.json\` for the image." "$first"
has "first: checksums of the files you have" "sha256sum -c --ignore-missing SHA256SUMS" "$first"
has "first: SBOM of the archive" "gh attestation verify ratchet-relay-server-0.1.0.tar.gz --repo example/server --predicate-type https://spdx.dev/Document/v2.3" "$first"
has "first: SBOM of the image" "gh attestation verify oci://ghcr.io/example/server:v0.1.0 --repo example/server --predicate-type https://spdx.dev/Document/v2.3" "$first"
has "first: cosign" "cosign verify ghcr.io/example/server:v0.1.0 --certificate-oidc-issuer https://token.actions.githubusercontent.com \\" "$first"
has "first: cosign identity" "  --certificate-identity '$URL/.github/workflows/image.yml@refs/heads/main'" "$first"

patch=$(bash "$TOOLS/release_notes.sh" v0.1.1 "$head" v0.1.0 "$URL" "" "")
expect "patch: exit" $? 0
has "patch: cherry-picked entry" "### D · PR 5" "$patch"
has "patch: edited header listed again" "### C · PR 4, edited" "$patch"
lacks "patch: old entry" "### A · PR 1" "$patch"
lacks "patch: no image" "gh attestation verify oci://ghcr.io/example/server:v0.1.1 --repo example/server" "$patch"
has "patch: source SBOM only" "- SBOMs (SPDX 2.3 JSON): \`ratchet-relay-server-0.1.1.spdx.json\` for the source." "$patch"
has "patch: SBOM of the archive" "gh attestation verify ratchet-relay-server-0.1.1.tar.gz --repo example/server --predicate-type https://spdx.dev/Document/v2.3" "$patch"
expect "patch: no cosign" "$(grep -c '^cosign ' <<< "$patch")" 0
has "patch: bug fix picked with its source" \
	"- Fix the log replay (issue 7) ([PR 9]($URL/pull/9)), from [PR 5]($URL/pull/5)" "$patch"
has "patch: plain commit" "- Bump to 0.1.1 ([PR 10]($URL/pull/10))" "$patch"
lacks "patch: commit before the previous release" "- Add a client frame ([PR 4]($URL/pull/4))" "$patch"

# release_sbom.sh: the SBOM of the source archive.
sbom=$(bash "$TOOLS/release_sbom.sh" v0.1.1 "$head" "$URL")
expect "sbom: exit" $? 0
has "sbom: version" '      "versionInfo": "0.1.1",' "$sbom"
has "sbom: commit" "      \"sourceInfo\": \"git commit $head\"," "$sbom"
has "sbom: namespace" "  \"documentNamespace\": \"$URL/releases/tag/v0.1.1/source-sbom\"," "$sbom"
has "sbom: purl" '          "referenceLocator": "pkg:github/example/server@v0.1.1"' "$sbom"
has "sbom: raft license" '      "licenseDeclared": "BSD-2-Clause",' "$sbom"
has "sbom: server license" '      "licenseDeclared": "AGPL-3.0-only AND Apache-2.0",' "$sbom"
has "sbom: OpenSSL range" '      "versionInfo": ">=3.5.0 <4.0.0",' "$sbom"
expect "sbom: same commit, same document" "$(bash "$TOOLS/release_sbom.sh" v0.1.1 "$head" "$URL")" "$sbom"
created=$(grep -oE '"created": "[^"]+"' <<< "$sbom")
expect "sbom: commit time in UTC" "$created" \
	"\"created\": \"$(TZ=UTC git log -1 --format=%cd --date=format-local:%Y-%m-%dT%H:%M:%SZ "$head")\""

if command -v jq > /dev/null; then
	jq -e . <<< "$sbom" > /dev/null
	expect "sbom: JSON" $? 0
else
	echo "note: no jq, the SBOM JSON is not parsed here (release.yml parses it)"
fi

bash "$TOOLS/release_sbom.sh" v0.1.1-rc.1 "$head" "$URL" > /dev/null 2>&1
expect "sbom: pre-release refused" $? 2
bash "$TOOLS/release_sbom.sh" v0.1.1 "$head" "https://example.com/a\"b" > /dev/null 2>&1
expect "sbom: odd repo url refused" $? 2
bash "$TOOLS/release_sbom.sh" v0.1.1 "$head" > /dev/null 2>&1
expect "sbom: wrong argument count" $? 2
bash "$TOOLS/release_sbom.sh" v0.1.1 no-such-commit "$URL" > /dev/null 2>&1
expect "sbom: unknown commit" $? 1

git tag v0.1.1 "$head"
git checkout -q main
minor=$(bash "$TOOLS/release_notes.sh" v0.2.0 main v0.1.1 "$URL" "" "")
has "minor: compare link" "Every change since v0.1.1: $URL/compare/v0.1.1...v0.2.0" "$minor"
lacks "minor: entry already in 0.1.1" "### D · PR 5" "$minor"

git checkout -q release/0.1
none=$(bash "$TOOLS/release_notes.sh" v0.1.2 HEAD v0.1.1 "$URL" "" "")
expect "patch with nothing new: None twice" "$(grep -cx 'None.' <<< "$none")" 2

git checkout -q main
cp CLIENT-CHANGES.md trimmed.md
bash "$TOOLS/release_trim_changes.sh" v0.1.0 "$cut" "$URL" trimmed.md
expect "trim: exit" $? 0
trimmed=$(cat trimmed.md)
has "trim: entry merged after the cut" "### D · PR 5" "$trimmed"
lacks "trim: entry at the cut" "### C · PR 4" "$trimmed"
lacks "trim: old baseline" "### not an entry" "$trimmed"
has "trim: new baseline" "\`${cut:0:12}\` (\`release/0.1\`). The changes before it are in the release notes of each" "$trimmed"
expect "trim: sections kept" "$(grep -c '^## ' trimmed.md)" 2
bash "$TOOLS/release_trim_changes.sh" v0.1.1 "$cut" "$URL" trimmed.md > /dev/null 2>&1
expect "trim: patch refused" $? 2

wiki=$WORK/wiki
mkdir -p "$wiki"
printf '# Home\n\n## Benchmarks\nNumbers.\n' > "$wiki/Home.md"
echo "Body." > "$WORK/notes.md"

for v in v0.1.0 v0.2.0 v0.1.1 v0.1.1; do
	bash "$TOOLS/release_wiki.sh" "$wiki" "$v" 2026-12-17 "sha256:$v" "$URL/releases/tag/$v" \
		"$WORK/notes.md"
	expect "wiki $v: exit" $? 0
done

bash "$TOOLS/release_wiki.sh" "$wiki" v0.1.2 2026-12-18 "" "$URL/releases/tag/v0.1.2" "$WORK/notes.md"
index=$(cat "$wiki/Releases.md")
expect "wiki: rows" "$(grep -c '^| \[' <<< "$index")" 4
expect "wiki: order" "$(grep -oE '^## [0-9.]+|^\| \[[0-9.]+\]' <<< "$index" | tr -d '#|[]' | xargs)" \
	"0.2 0.2.0 0.1 0.1.2 0.1.1 0.1.0"
has "wiki: row without an image" "| [0.1.2](Release-v0.1.2) | 2026-12-18 | - | [GitHub]($URL/releases/tag/v0.1.2) |" "$index"
has "wiki: page" "Body." "$(cat "$wiki/Release-v0.1.1.md")"
expect "wiki: Home section once" "$(grep -cx '## Releases' "$wiki/Home.md")" 1
expect "wiki: Home section before Benchmarks" "$(grep -E '^## ' "$wiki/Home.md" | xargs)" \
	"## Releases ## Benchmarks"

bash "$TOOLS/release_notes.sh" v0.1.0 "$cut" "" "$URL" "" > /dev/null 2>&1
expect "notes: wrong argument count" $? 2

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS check(s) failed"
	exit 1
fi

echo "release scripts: all checks passed"
