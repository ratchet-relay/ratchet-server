#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_release_stage.sh <cmake> <source dir> <work dir>
# Checks how cmake/rr_version.cmake takes the stage from cmake/rr_release_stage, the file the
# release source archive carries: configures a stub project with the version files of <source dir>
# with and without the file, with a wrong one, and inside a git checkout.
set -u

CMAKE=$1
SRC=$2
WORK=$3
FAILS=0

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

rm -rf "$WORK"
mkdir -p "$WORK"

# configure <case> <marker text, or - for none> <git: yes|no>: prints the version string, or
# FAILED when the configure stops.
configure() {
	local dir=$WORK/$1

	mkdir -p "$dir/src/cmake"
	cp "$SRC/cmake/rr_version.cmake" "$SRC/cmake/rr_version_string.cmake" \
		"$SRC/cmake/rr_version_fill.cmake" "$SRC/cmake/rr_client_version.h.in" "$dir/src/cmake/" \
		|| exit 1
	cat > "$dir/src/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(ratchet_relay VERSION 0.1.2 LANGUAGES NONE)
set(RR_VERSION_BRANCH_STAGE patch-dev)
add_library(rr_flags INTERFACE)
include(cmake/rr_version.cmake)
EOF

	if [ "$2" != - ]; then
		printf '%s' "$2" > "$dir/src/cmake/rr_release_stage"
	fi

	if [ "$3" = yes ]; then
		mkdir "$dir/src/.git"
	fi

	if "$CMAKE" -S "$dir/src" -B "$dir/build" > "$dir/log" 2>&1; then
		sed -nE 's/^#define RRC_BUILD_VERSION_STRING "(.*)"$/\1/p' \
			"$dir/build/src/client/client_version_string.h"
	else
		echo FAILED
	fi
}

expect() {
	if [ "$2" != "$3" ]; then
		fail "$1: expected [$3], got [$2] (log: $WORK/$1/log)"
	fi
}

expect "no marker" "$(configure none - no)" 0.1.2-dev
expect "marker release" "$(configure release release no)" 0.1.2
expect "marker with a newline" "$(configure newline $'release\n' no)" 0.1.2
expect "marker with another stage" "$(configure other dev no)" FAILED
expect "marker in a git checkout" "$(configure git release yes)" FAILED

if ! grep -q "only the release source archive has it" "$WORK/git/log"; then
	fail "marker in a git checkout: no reason in the log"
fi

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS check(s) failed"
	exit 1
fi

echo "release stage: all checks passed"
