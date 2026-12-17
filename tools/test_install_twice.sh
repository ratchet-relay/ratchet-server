#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_install_twice.sh <cmake> <build dir> <work dir> <prefix> <bin dir> <built tool>
#            <version file>
# Installs the build twice into one DESTDIR and checks that the second install reports no error
# and that the installed tool still runs. The installed tool and the bash tools, which the install
# writes, print the version of the build (rr_version.txt). Between the installs the installed tool
# gets the time of the built one, as after an install run right after the build: CMake then skips
# its copy.
set -u

CMAKE=$1
BUILD=$2
WORK=$3
PREFIX=$4
BIN_DIR=$5
BUILT=$6
TOOL=$(basename "$BUILT")
VERSION=$(cat "$7") || exit 1
FAILS=0

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

# install_once <log>: install the build into $WORK/dest; the output goes to <log>.
install_once() {
	DESTDIR=$WORK/dest "$CMAKE" --install "$BUILD" --prefix "$PREFIX" > "$1" 2>&1 \
		|| fail "install exited non-zero: $(cat "$1")"

	if grep -i 'error' "$1"; then
		fail "install printed an error (log: $1)"
	fi
}

rm -rf "$WORK"
mkdir -p "$WORK"

case $BIN_DIR in
	/*) INSTALLED=$WORK/dest$BIN_DIR/$TOOL ;;
	*) INSTALLED=$WORK/dest$PREFIX/$BIN_DIR/$TOOL ;;
esac

install_once "$WORK/first.log"
touch -r "$BUILT" "$INSTALLED"
install_once "$WORK/second.log"

"$INSTALLED" --help > "$WORK/run.log" 2>&1 \
	|| fail "the installed $TOOL does not run: $(cat "$WORK/run.log")"

for name in "$TOOL" rr_ctl rr_certgen ratchetize; do
	got=$("$(dirname "$INSTALLED")/$name" --version 2>&1)

	if [ "$got" != "$name $VERSION" ]; then
		fail "the installed $name --version: '$got', wanted '$name $VERSION'"
	fi
done

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS check(s) failed" >&2
	exit 1
fi

echo "PASS"
