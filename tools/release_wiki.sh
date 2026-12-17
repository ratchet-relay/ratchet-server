#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: release_wiki.sh <wiki dir> <version> <date> <digest> <release url> <notes file>
# Writes the release notes of <version> (vX.Y.Z) to the wiki checkout <wiki dir> as page
# Release-<version>, and its row in the Releases index: lines newest first, versions newest first
# in each line. A row for <version> that is there is replaced, so a rerun changes nothing else.
# Home gets a Releases section once. <digest> is the image digest, empty when there is none.
set -u

if [ $# -ne 6 ]; then
	echo "usage: release_wiki.sh <wiki dir> <version> <date> <digest> <release url> <notes file>" >&2
	exit 2
fi

WIKI=$1
VERSION=$2
DATE=$3
DIGEST=$4
RELEASE_URL=$5
NOTES=$6

if ! printf '%s' "$VERSION" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+$'; then
	echo "release_wiki.sh: version must look like v0.1.0, not '$VERSION'" >&2
	exit 2
fi

page=Release-$VERSION
image="-"

if [ -n "$DIGEST" ]; then
	image="\`$DIGEST\`"
fi

{
	echo "# Ratchet Relay Server ${VERSION#v}"
	echo
	echo "Released $DATE. Downloads: [GitHub release]($RELEASE_URL). All releases: [Releases](Releases)."
	echo
	cat "$NOTES"
} > "$WIKI/$page.md" || exit 1

# Rows are kept as "version|date|image|release url", one per release.
rows=""

if [ -f "$WIKI/Releases.md" ]; then
	rows=$(sed -nE 's/^\| \[[0-9.]+\]\(Release-(v[0-9.]+)\) \| ([^|]+) \| ([^|]+) \| \[GitHub\]\(([^)]+)\) \|$/\1|\2|\3|\4/p' \
		"$WIKI/Releases.md" | grep -v "^$VERSION|" || true)
fi

rows=$(printf '%s\n%s|%s|%s|%s\n' "$rows" "$VERSION" "$DATE" "$image" "$RELEASE_URL" \
	| grep -v '^$' | sort -t '|' -k 1,1 -r -V)

{
	echo "# Releases"
	echo
	echo "Every release of Ratchet Relay Server, newest line first. Each page holds the release notes;"
	echo "the downloads, checksums and provenance are on the GitHub release."
	last=""

	while IFS='|' read -r v d i u; do
		nums=${v#v}
		l=${nums%.*}

		if [ "$l" != "$last" ]; then
			echo
			echo "## $l"
			echo
			echo "| Version | Date | Image digest | Downloads |"
			echo "|---|---|---|---|"
			last=$l
		fi

		echo "| [$nums](Release-$v) | $d | $i | [GitHub]($u) |"
	done <<< "$rows"
} > "$WIKI/Releases.md" || exit 1

if [ -f "$WIKI/Home.md" ] && ! grep -qx '## Releases' "$WIKI/Home.md"; then
	section=$'## Releases\nRelease notes of every version, with links to the downloads: **[Releases](Releases)**.\n'

	if grep -qx '## Benchmarks' "$WIKI/Home.md"; then
		RR_SECTION=$section awk '$0 == "## Benchmarks" { print ENVIRON["RR_SECTION"] } { print }' \
			"$WIKI/Home.md" \
			> "$WIKI/Home.md.new" || exit 1
	else
		{
			cat "$WIKI/Home.md"
			echo
			printf '%s' "$section"
		} > "$WIKI/Home.md.new" || exit 1
	fi

	mv "$WIKI/Home.md.new" "$WIKI/Home.md" || exit 1
fi
