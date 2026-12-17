#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: release_tags.sh latest|previous <version>   (the repository's tags on stdin, one per line)
# Release rules on version tags, for release.yml and image.yml. Only vX.Y.Z tags count; any other
# line is ignored.
#   latest    prints true when <version> is the highest release, with <version> counted as a tag
#             (it may not exist yet), else false: only the highest moves :latest.
#   previous  prints the release the notes of <version> start from: the highest release below it
#             (for a patch X.Y.Z one of X.Y, since X.Y.0 exists). Prints nothing for the first
#             release.
set -u

MODE=${1-}
VERSION=${2-}

if [ $# -ne 2 ] || ! printf '%s' "$VERSION" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+$'; then
	echo "usage: release_tags.sh latest|previous vX.Y.Z < tags" >&2
	exit 2
fi

releases=$( (grep -E '^v[0-9]+\.[0-9]+\.[0-9]+$' || true) | sort -u -V)

case "$MODE" in
	latest)
		highest=$(printf '%s\n%s\n' "$releases" "$VERSION" | grep -v '^$' | sort -V | tail -n 1)

		if [ "$highest" = "$VERSION" ]; then
			echo true
		else
			echo false
		fi
		;;
	previous)
		printf '%s\n%s\n' "$releases" "$VERSION" | grep -v '^$' | sort -u -V \
			| grep -B 1 -x -F "$VERSION" | grep -v -x -F "$VERSION" || true
		;;
	*)
		echo "usage: release_tags.sh latest|previous vX.Y.Z < tags" >&2
		exit 2
		;;
esac
