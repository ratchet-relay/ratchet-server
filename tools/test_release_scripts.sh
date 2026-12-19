#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_release_scripts.sh <tools dir> <work dir> [release_rehearsal]
# Checks the release scripts (release_tags, release_notes, release_trim_changes, release_wiki) on a
# throwaway git repository and wiki folder: a main line, a cut, a cherry-pick with -x on the release
# branch and an entry whose header was edited. With the built release_rehearsal, checks it against
# a fake gh and a git that does not push: every change names the rehearsal, never ratchet-server.
set -u

TOOLS=$1
WORK=$2
RH_TOOL=${3:-}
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
has "first: cosign 3 label" "# cosign 3:" "$first"
has "first: cosign 2 label" "# cosign 2.6 or later (an older cosign finds no signature):" "$first"
has "first: cosign 2 identity" "  --certificate-identity '$URL/.github/workflows/image.yml@refs/heads/main' \\" "$first"
has "first: cosign 2 bundle format" "  --new-bundle-format" "$first"
expect "first: cosign commands" "$(grep -c '^cosign verify ' <<< "$first")" 2

patch=$(bash "$TOOLS/release_notes.sh" v0.1.1 "$head" v0.1.0 "$URL" "" "")
expect "patch: exit" $? 0
has "patch: cherry-picked entry" "### D · PR 5" "$patch"
has "patch: edited header listed again" "### C · PR 4, edited" "$patch"
lacks "patch: old entry" "### A · PR 1" "$patch"
lacks "patch: no image" "gh attestation verify oci://ghcr.io/example/server:v0.1.1 --repo example/server" "$patch"
has "patch: source SBOM only" "- SBOMs (SPDX 2.3 JSON): \`ratchet-relay-server-0.1.1.spdx.json\` for the source." "$patch"
has "patch: SBOM of the archive" "gh attestation verify ratchet-relay-server-0.1.1.tar.gz --repo example/server --predicate-type https://spdx.dev/Document/v2.3" "$patch"
expect "patch: no cosign" "$(grep -c 'cosign' <<< "$patch")" 0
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

if [ -n "$RH_TOOL" ]; then
	RH=$WORK/rehearsal
	mkdir -p "$RH/bin" "$RH/state" "$RH/src/.github/workflows"
	export RH_LOG=$RH/gh.log RH_STATE=$RH/state REAL_GIT
	REAL_GIT=$(command -v git)
	DA=sha256:$(printf 'a%.0s' {1..64})
	DB=sha256:$(printf 'b%.0s' {1..64})
	export DA DB

	cat > "$RH/bin/gh" <<'GH'
#!/usr/bin/env bash
echo "$*" >> "$RH_LOG"
nf() { echo '{"message":"Not Found","status":"404"}'; echo "gh: Not Found (HTTP 404)" >&2; exit 1; }
[ "$1" = config ] && exit 0
if [ "$1" = secret ]; then cat > /dev/null; exit 0; fi
shift
method=GET
if [ "$1" = -X ]; then method=$2; shift 2; fi
[ "$1" = --paginate ] && shift
if [ "$1" = -i ] && [ "$2" = user ]; then
	printf 'HTTP/2.0 200 OK\r\nX-Oauth-Scopes: %s\r\n\r\n{}\n' \
		"$(cat "$RH_STATE/scopes" 2> /dev/null || echo 'repo, workflow, delete_repo, read:packages, delete:packages')"
	exit 0
fi
path=$1
prev=
for a; do [ "$prev" = --input ] && cat "$a" >> "$RH_LOG"; prev=$a; done
R=repos/ratchet-relay/ratchet-server-rehearsal
case "$method $path" in
"GET $R") [ -e "$RH_STATE/repo" ] || nf; echo 42 ;;
"GET $R/releases") echo "$DA" ;;
"GET orgs/ratchet-relay/actions/secrets/RELEASE_APP_PRIVATE_KEY") [ -e "$RH_STATE/orgsecret" ] || nf ;;
"GET orgs/ratchet-relay/packages/container/ratchet-server-rehearsal") [ -e "$RH_STATE/package" ] || nf ;;
"GET orgs/ratchet-relay/packages/container/ratchet-server-rehearsal/versions") echo "$DB" ;;
"GET repos/ratchet-relay/ratchet-server/actions/variables/RELEASE_APP_ID") echo 123 ;;
"GET repos/ratchet-relay/ratchet-server/rulesets") echo 7 ;;
"GET repos/ratchet-relay/ratchet-server/rulesets/7") echo '{"name":"main"}' ;;
"POST orgs/ratchet-relay/repos") touch "$RH_STATE/repo" ;;
"POST $R/rulesets")
	if [ -e "$RH_STATE/badrule" ]; then
		echo '{"message":"Validation Failed","errors":["Name must be unique"]}'
		echo "gh: Validation Failed (HTTP 422)" >&2
		exit 1
	fi
	if [ -e "$RH_STATE/noapp" ]; then
		rm -f "$RH_STATE/noapp"
		echo '{"errors":["Actor ratchet-release integration must be part of the ruleset source or owner organization"]}'
		echo "gh: Validation Failed (HTTP 422)" >&2
		exit 1
	fi
	echo '{"id":9}' ;;
"DELETE $R") rm -f "$RH_STATE/repo" ;;
"DELETE orgs/ratchet-relay/packages/container/ratchet-server-rehearsal") rm -f "$RH_STATE/package" ;;
"POST orgs/ratchet-relay/attestations/delete-request") [ -e "$RH_STATE/sticky" ] || rm -f "$RH_STATE/attest" ;;
"POST orgs/ratchet-relay/attestations/bulk-list") [ -e "$RH_STATE/attest" ] && echo 2 || echo 0 ;;
esac
exit 0
GH
	cat > "$RH/bin/git" <<'GIT'
#!/usr/bin/env bash
for a; do
	if [ "$a" = push ]; then
		echo "git $*" >> "$RH_LOG"
		exit 0
	fi
done
exec "$REAL_GIT" "$@"
GIT
	chmod +x "$RH/bin/gh" "$RH/bin/git"

	cd "$RH/src" || exit 1
	git init -q -b main .
	git config user.name test
	git config user.email test@example.invalid
	echo "# Server" > README.md
	echo "name: Release" > .github/workflows/release.yml
	printf 'on:\n  schedule:\n    - cron: "0 6 * * *"\n' > .github/workflows/nightly.yml
	printf 'on:\n  pull_request:\n' > .github/workflows/ci.yml
	git add -A
	git commit -qm "Source"
	src_sha=$(git rev-parse HEAD)
	echo "app key" > "$RH/app.key"

	rh() {
		PATH="$RH/bin:$PATH" RR_TEST_REHEARSAL_POLL=1 "$RH_TOOL" "$@" > "$RH/out" 2>&1
	}

	# The changes in the log: "api -X METHOD PATH ...", "secret set ...", "git ... push ...".
	writes() {
		grep -E '^(api -X|secret|git )' "$RH_LOG" || true
	}

	no_source_writes() {
		if writes | grep -Eq 'ratchet-relay/ratchet-server([/ .:]|$)'; then
			fail "$1: changed ratchet-server: $(writes | grep -E 'ratchet-relay/ratchet-server([/ .:]|$)')"
		fi
	}

	: > "$RH_LOG"
	rh up --commit=main --key-file="$RH/app.key"
	expect "rehearsal up: exit" $? 0
	log=$(writes)
	has "up: creates the repository" "api -X POST orgs/ratchet-relay/repos -f name=ratchet-server-rehearsal -f description=Release rehearsal of ratchet-server, deleted after each run. Not for use. -f visibility=public -F has_issues=false -F has_projects=false -F has_wiki=true --silent" "$log"
	has "up: key as the repository secret" "secret set RELEASE_APP_PRIVATE_KEY --repo ratchet-relay/ratchet-server-rehearsal" "$log"
	has "up: copies RELEASE_APP_ID" "api -X POST repos/ratchet-relay/ratchet-server-rehearsal/actions/variables --silent -f name=RELEASE_APP_ID -f value=123" "$log"
	has "up: disables the scheduled workflow" "api -X PUT repos/ratchet-relay/ratchet-server-rehearsal/actions/workflows/nightly.yml/disable --silent" "$log"
	lacks "up: leaves the others" "api -X PUT repos/ratchet-relay/ratchet-server-rehearsal/actions/workflows/ci.yml/disable --silent" "$log"
	expect "up: copies the ruleset" "$(grep -c 'rulesets --input' <<< "$log")" 1
	expect "up: no app click when the app is on" "$(grep -cF 'Now, by hand' "$RH/out")" 0
	expect "up: pushes with gh's credential" \
		"$(grep -cF -- '-c credential.helper= -c credential.helper=!gh auth git-credential push' <<< "$log")" 1
	no_source_writes "up"
	push=$(grep '^git .*push' <<< "$log")
	expect "up: pushes once" "$(grep -c . <<< "$push")" 1
	pushed=$(sed -nE 's#.* https://github.com/ratchet-relay/ratchet-server-rehearsal.git ([0-9a-f]+):refs/heads/main$#\1#p' <<< "$push")
	expect "up: main is the banner on the commit" "$(git rev-parse "$pushed^" 2> /dev/null)" "$src_sha"
	has "up: banner" "> **Release rehearsal of ratchet-server, deleted after each run. Not for use.** The project is https://github.com/ratchet-relay/ratchet-server." "$(git show "$pushed:README.md" 2> /dev/null)"
	expect "up: checkout untouched" "$(git rev-parse HEAD) $(git status --porcelain)" "$src_sha "

	: > "$RH_LOG"
	rh up --commit=main --key-file="$RH/app.key"
	expect "up when the repository exists: exit" $? 1
	expect "up when the repository exists: changes" "$(writes)" ""

	rm -f "$RH/state/repo"
	echo "repo, delete_repo, read:packages, delete:packages" > "$RH/state/scopes"
	: > "$RH_LOG"
	rh up --commit=main --key-file="$RH/app.key"
	expect "up without the workflow scope: exit" $? 1
	has "up without the workflow scope: names it" "release_rehearsal: gh lacks the scopes workflow: gh auth refresh -h github.com -s workflow,delete_repo,read:packages,delete:packages" "$(cat "$RH/out")"
	expect "up without the workflow scope: changes" "$(writes)" ""
	rm -f "$RH/state/scopes"

	touch "$RH/state/noapp"
	: > "$RH_LOG"
	rh up --commit=main --key-file="$RH/app.key"
	expect "up before the app is on: exit" $? 0
	has "up before the app is on: asks for it" "Now, by hand: Org settings > GitHub Apps > ratchet-release > Configure: add ratchet-relay/ratchet-server-rehearsal" "$(cat "$RH/out")"
	expect "up before the app is on: copies after the wait" "$(writes | grep -c 'rulesets --input')" 2

	rm -f "$RH/state/repo"
	touch "$RH/state/badrule"
	: > "$RH_LOG"
	rh up --commit=main --key-file="$RH/app.key"
	expect "up with a refused ruleset: exit" $? 1
	expect "up with a refused ruleset: says so" "$(grep -c 'cannot copy the ruleset in .*: {"message":"Validation Failed"' "$RH/out")" 1
	expect "up with a refused ruleset: no wait" "$(grep -cF 'Now, by hand' "$RH/out")" 0
	rm -f "$RH/state/badrule"

	: > "$RH_LOG"
	rh up --commit=main --key-file="$RH/none.key"
	expect "up without a key file: exit" $? 1
	expect "up without a key file: no gh call" "$(cat "$RH_LOG")" ""

	rm -f "$RH/state/repo"
	: > "$RH_LOG"
	rh up --commit=main
	expect "up without key or org secret: exit" $? 1
	expect "up without key or org secret: changes" "$(writes)" ""

	: > "$RH_LOG"
	rh status --commit=main
	expect "status --commit: exit" $? 2
	rh down
	expect "down with nothing: exit" $? 0
	rh status
	expect "status with nothing: exit" $? 3
	expect "status with nothing: no 404 body" "$(grep -cF '"message"' "$RH/out")" 0

	touch "$RH/state/repo" "$RH/state/package" "$RH/state/attest" "$RH/state/orgsecret"
	: > "$RH_LOG"
	rh down
	expect "down dry run: exit" $? 5
	expect "down dry run: changes" "$(writes)" ""
	rh status
	expect "status with a repository: exit" $? 0

	touch "$RH/state/sticky"
	: > "$RH_LOG"
	rh down --force
	expect "down with attestations left: exit" $? 1
	has "down with attestations left: says so" "release_rehearsal: attestations still listed: 2 digests" "$(cat "$RH/out")"
	rm -f "$RH/state/sticky"
	touch "$RH/state/repo" "$RH/state/package" "$RH/state/attest"

	: > "$RH_LOG"
	rh down --force
	expect "down: exit" $? 0
	order=$(writes | grep -v bulk-list | sed -E 's/^api -X ([A-Z]+) ([^ ]+).*/\1 \2/')
	expect "down: changes in order" "$(xargs <<< "$order")" "POST orgs/ratchet-relay/attestations/delete-request DELETE orgs/ratchet-relay/actions/secrets/RELEASE_APP_PRIVATE_KEY/repositories/42 DELETE orgs/ratchet-relay/packages/container/ratchet-server-rehearsal DELETE repos/ratchet-relay/ratchet-server-rehearsal"
	has "down: deletes the attestations of both digests" "{\"subject_digests\":[\"$DA\",\"$DB\"]}" "$(cat "$RH_LOG")"
	no_source_writes "down"
	rh status
	expect "status after down: exit" $? 3

	# The guard of every change, called directly on paths the tool never builds.
	for path in repos/ratchet-relay/ratchet-server/rulesets repos/ratchet-relay/ratchet-server \
		repos/ratchet-relay/ratchet-server-rehearsalx orgs/ratchet-relay/actions/variables; do
		: > "$RH_LOG"
		PATH="$RH/bin:$PATH" bash -c 'source "$1"; api_write DELETE "$2"' _ "$RH_TOOL" "$path" \
			> /dev/null 2>&1
		expect "guard refuses $path: exit" $? 1
		expect "guard refuses $path: no gh call" "$(cat "$RH_LOG")" ""
	done

	cd "$WORK" || exit 1
fi

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS check(s) failed"
	exit 1
fi

echo "release scripts: all checks passed"
