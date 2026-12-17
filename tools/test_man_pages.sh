#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_man_pages.sh <man dir> <work dir> <version file> <page>=<tool> ...
# Each page names the version of the build (rr_version.txt) in its .Os line. Each command and long
# option that a tool's help names must be in its page. With mandoc on the
# PATH every page must also lint clean.
set -u

MAN=$1
WORK=$2
VERSION=$(cat "$3") || exit 1
shift 3
FAILS=0

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

rm -rf "$WORK"
mkdir -p "$WORK"

# help <tool>: the help of the tool, then the help of each command, when the command comes first.
help() {
	local tool=$1 cmd

	"$tool" --help 2>&1
	"$tool" --help 2>&1 | grep -qE '^Usage: [^ ]+ COMMAND' || return 0

	for cmd in $("$tool" --help 2>&1 | awk '/^Commands:/ { on = 1; next } on && /^  [a-z]/ { print $1 }'); do
		"$tool" "$cmd" --help 2>&1
	done
}

for pair in "$@"; do
	page=${pair%%=*}
	tool=${pair#*=}
	file=$MAN/$page

	if [ ! -f "$file" ]; then
		fail "$page: no such page in $MAN"
		continue
	fi

	if ! grep -qxF ".Os Ratchet Relay $VERSION" "$file"; then
		fail "$page: $(grep -m 1 '^\.Os' "$file"), wanted '.Os Ratchet Relay $VERSION'"
	fi

	help "$tool" > "$WORK/help.txt"

	if ! grep -q 'Usage' "$WORK/help.txt"; then
		fail "$page: $tool --help printed no usage"
		continue
	fi

	for opt in $(grep -oE -- '--[a-z][a-z0-9-]*' "$WORK/help.txt" | sort -u); do
		if ! grep -qE -- "Fl -${opt#--}( |$)" "$file"; then
			fail "$page: the help of $tool names $opt, the page does not"
		fi
	done

	for cmd in $(awk '/^Commands:/ { on = 1; next } on && /^  [a-z]/ { print $1 } on && /^$/ { on = 0 }' \
		"$WORK/help.txt"); do
		if ! grep -qE -- "^\.(Ss|It Cm) $cmd$" "$file"; then
			fail "$page: the help of $tool names the command $cmd, the page does not"
		fi
	done
done

if command -v mandoc > /dev/null 2>&1; then
	for file in "$MAN"/*.[18]; do
		if ! mandoc -T lint -W warning "$file" > "$WORK/lint.txt" 2>&1 || [ -s "$WORK/lint.txt" ]; then
			fail "$(basename "$file"): mandoc -T lint: $(cat "$WORK/lint.txt")"
		fi
	done
else
	echo "mandoc is not installed: the pages are not linted"
fi

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS failure(s)" >&2
	exit 1
fi

echo "ok"
