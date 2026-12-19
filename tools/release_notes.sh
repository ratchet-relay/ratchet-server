#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: release_notes.sh <version> <commit> <previous> <repo url> <image> <digest>
# Prints the release notes of <version> (vX.Y.Z) made from <commit>, in the git checkout it runs
# in, which must have the whole history. <previous> is the release the notes start from
# (release_tags.sh previous), empty for the first release. <image> and <digest> name the pushed
# image; empty when there is none.
#
# Client changes: the CLIENT-CHANGES.md entries ("### " sections under "## Changes") at <commit>
# whose header line is not at <previous>; every entry for the first release. An entry whose header
# was edited after <previous> is listed again.
# Pull requests: for a patch, every commit since <previous>, with the main pull request a
# cherry-pick (git cherry-pick -x) came from; for a minor, a link to the comparison.
set -u

if [ $# -ne 6 ]; then
	echo "usage: release_notes.sh <version> <commit> <previous> <repo url> <image> <digest>" >&2
	exit 2
fi

VERSION=$1
COMMIT=$2
PREVIOUS=$3
REPO_URL=$4
IMAGE=$5
DIGEST=$6

if ! printf '%s' "$VERSION" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+$'; then
	echo "release_notes.sh: version must look like v0.1.0, not '$VERSION'" >&2
	exit 2
fi

nums=${VERSION#v}
line=${nums%.*}
patch=${nums##*.}
repo=${REPO_URL#https://github.com/}
archive=ratchet-relay-server-$nums.tar.gz
SPDX=https://spdx.dev/Document/v2.3
OIDC_ISSUER=https://token.actions.githubusercontent.com
sboms=""

if [ -n "$IMAGE" ]; then
	sboms=", \`ratchet-relay-server-$nums-image-amd64.spdx.json\` and"
	sboms+=" \`ratchet-relay-server-$nums-image-arm64.spdx.json\` for the image"
fi

COMMIT=$(git rev-parse --verify "$COMMIT^{commit}") || exit 1
current=$(git show "$COMMIT:CLIENT-CHANGES.md") || exit 1
before=""

if [ -n "$PREVIOUS" ]; then
	before=$(git show "$PREVIOUS:CLIENT-CHANGES.md") || exit 1
fi

# "Title (#12)" -> "Title ([PR 12](url))"; a leading "#34 " (a bug fix) -> " (issue 34)".
pr_line() {
	printf '%s\n' "$1" | sed -E \
		-e 's@^#([0-9]+) (.*)$@\2 (issue \1)@' \
		-e "s@ \\(#([0-9]+)\\)(.*)\$@\\2 ([PR \\1]($REPO_URL/pull/\\1))@"
}

echo "Ratchet Relay Server $nums, built from commit ${COMMIT:0:12} on \`release/$line\`."
echo
echo "## Get it"
echo

if [ -n "$IMAGE" ]; then
	echo "- Image for linux/amd64 and linux/arm64: \`$IMAGE:$VERSION\` (\`$DIGEST\`)"
fi

echo "- Source: \`$archive\`. It builds as release $nums with plain CMake (README.md)."
echo "- SBOMs (SPDX 2.3 JSON): \`ratchet-relay-server-$nums.spdx.json\` for the source$sboms."
echo
echo "## Check what you downloaded"
echo
echo '```'
echo "sha256sum -c --ignore-missing SHA256SUMS"
echo "gh attestation verify $archive --repo $repo"
echo "gh attestation verify $archive --repo $repo --predicate-type $SPDX"

if [ -n "$IMAGE" ]; then
	echo "gh attestation verify oci://$IMAGE:$VERSION --repo $repo"
	echo "gh attestation verify oci://$IMAGE:$VERSION --repo $repo --predicate-type $SPDX"
	echo "# cosign 3:"
	echo "cosign verify $IMAGE:$VERSION --certificate-oidc-issuer $OIDC_ISSUER \\"
	echo "  --certificate-identity '$REPO_URL/.github/workflows/image.yml@refs/heads/main'"
	echo "# cosign 2.6 or later (an older cosign finds no signature):"
	echo "cosign verify $IMAGE:$VERSION --certificate-oidc-issuer $OIDC_ISSUER \\"
	echo "  --certificate-identity '$REPO_URL/.github/workflows/image.yml@refs/heads/main' \\"
	echo "  --new-bundle-format"
fi

echo '```'
echo
echo "## Client changes"
echo

if [ -z "$PREVIOUS" ]; then
	echo "The first release: every change a client can see since the baseline of CLIENT-CHANGES.md."
else
	echo "Changes a client can see since $PREVIOUS (CLIENT-CHANGES.md)."
fi

echo
entries=$(awk -v before_file=<(printf '%s\n' "$before") '
	BEGIN {
		while ((getline l < before_file) > 0) {
			if (l ~ /^## /) {
				in_changes = (l == "## Changes")
			} else if (in_changes && l ~ /^### /) {
				seen[l] = 1
			}
		}
		in_changes = 0
	}
	/^## / { in_changes = ($0 == "## Changes"); keep = 0; next }
	in_changes && /^### / { keep = !($0 in seen) }
	in_changes && keep { print }
' <<< "$current") || exit 1

if [ -n "$entries" ]; then
	printf '%s\n' "$entries"
else
	echo "None."
fi

echo
echo "## Pull requests"
echo

if [ -z "$PREVIOUS" ]; then
	echo "The first release."
elif [ "$patch" -eq 0 ]; then
	echo "Every change since $PREVIOUS: $REPO_URL/compare/$PREVIOUS...$VERSION"
else
	count=0

	while read -r sha; do
		subject=$(git log -1 --format=%s "$sha")
		picked=$(git log -1 --format=%B "$sha" \
			| sed -nE 's/^\(cherry picked from commit ([0-9a-f]+)\)$/\1/p' | tail -n 1)
		text=$(pr_line "$subject")

		if [ -n "$picked" ]; then
			from=$(git log -1 --format=%s "$picked" 2> /dev/null \
				| sed -nE 's/.* \(#([0-9]+)\)$/\1/p')

			if [ -n "$from" ]; then
				text="$text, from [PR $from]($REPO_URL/pull/$from)"
			else
				text="$text, from commit ${picked:0:12}"
			fi
		fi

		echo "- $text"
		count=$((count + 1))
	done < <(git rev-list --reverse "$PREVIOUS..$COMMIT")

	if [ "$count" -eq 0 ]; then
		echo "None."
	fi
fi
