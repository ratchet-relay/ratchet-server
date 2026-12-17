#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: release_trim_changes.sh <version> <cut commit> <repo url> <file>
# After the cut of release X.Y, rewrites <file> (CLIENT-CHANGES.md on main): drops every entry
# ("### " section under "## Changes") whose header line is at <cut commit>, keeps the entries
# merged on main since, and moves the baseline to release <version> (vX.Y.0). Run it in the git
# checkout that has <cut commit>.
set -u

if [ $# -ne 4 ]; then
	echo "usage: release_trim_changes.sh <version> <cut commit> <repo url> <file>" >&2
	exit 2
fi

VERSION=$1
CUT=$2
REPO_URL=$3
FILE=$4

if ! printf '%s' "$VERSION" | grep -Eq '^v[0-9]+\.[0-9]+\.0$'; then
	echo "release_trim_changes.sh: version must be a minor release, as v0.1.0, not '$VERSION'" >&2
	exit 2
fi

nums=${VERSION#v}
line=${nums%.*}
cut=$(git rev-parse --verify "$CUT^{commit}") || exit 1
at_cut=$(git show "$cut:CLIENT-CHANGES.md") || exit 1

if ! grep -qx '## Baseline' "$FILE" || ! grep -qx '## Changes' "$FILE"; then
	echo "release_trim_changes.sh: $FILE has no '## Baseline' or '## Changes' section" >&2
	exit 1
fi

out=$(awk -v cut_file=<(printf '%s\n' "$at_cut") -v version="$VERSION" -v line="$line" \
	-v short="${cut:0:12}" -v url="$REPO_URL" '
	BEGIN {
		while ((getline l < cut_file) > 0) {
			if (l ~ /^## /) {
				in_changes = (l == "## Changes")
			} else if (in_changes && l ~ /^### /) {
				at_cut[l] = 1
			}
		}
		in_changes = 0
	}
	/^## / {
		in_baseline = ($0 == "## Baseline")
		in_changes = ($0 == "## Changes")
		drop = 0
		print
		if (in_baseline) {
			print ""
			print "Before the first entry below, the reference is release " version ", cut from main at commit"
			print "`" short "` (`release/" line "`). The changes before it are in the release notes of each"
			print "version: " url "/releases."
			print ""
		}
		next
	}
	in_baseline { next }
	in_changes && /^### / { drop = ($0 in at_cut) }
	drop { next }
	{ print }
' < "$FILE") || exit 1

printf '%s\n' "$out" | cat -s > "$FILE"
