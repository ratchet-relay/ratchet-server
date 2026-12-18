#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_install_components.sh <cmake> <build dir> <work dir> <prefix> <bin dir> <lib dir>
#            <include dir>
# The folders are absolute, as the configure joined them. Installs each install component of
# cmake/package.cmake on its own and checks what it holds: the libraries alone in client and
# protobuf, no static library or server header in server or devel, only the extension API of the
# abi headers in devel, nothing outside a component, and all components together give the whole
# install.
set -u

CMAKE=$1
BUILD=$2
WORK=$3
PREFIX=$4
BIN=$5
LIB=$6
INC=$7
COMPONENTS="server client protobuf devel internal layout"
FAILS=0

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

# install_into <folder> [component]: installs the build (one component, or all) and lists its
# files and links, one absolute install path per line, in <folder>.list.
install_into() {
	local dest=$1 log=$1.log

	shift
	rm -rf "$dest"

	if [ $# -eq 1 ]; then
		set -- --component "$1"
	fi

	DESTDIR=$dest "$CMAKE" --install "$BUILD" --prefix "$PREFIX" "$@" > "$log" 2>&1 \
		|| fail "install $* exited non-zero: $(cat "$log")"

	if [ -d "$dest" ]; then
		(cd "$dest" && find . ! -type d | sed 's|^\.||' | LC_ALL=C sort) > "$dest.list"
	else
		: > "$dest.list"
	fi
}

# only <component> <description> <extended regex>: every path of the component matches.
only() {
	local bad

	bad=$(grep -Ev "$3" "$WORK/$1.list")

	if [ -n "$bad" ]; then
		fail "$1 holds files other than $2: $bad"
	fi
}

# has <component> <path>: the component installs the path.
has() {
	grep -Fxq "$2" "$WORK/$1.list" || fail "$1 does not install $2"
}

# none <component> <description> <extended regex>: no path of the component matches.
none() {
	local bad

	bad=$(grep -E "$3" "$WORK/$1.list")

	if [ -n "$bad" ]; then
		fail "$1 holds $2: $bad"
	fi
}

rm -rf "$WORK"
mkdir -p "$WORK"

install_into "$WORK/all"

for c in $COMPONENTS Unspecified; do
	install_into "$WORK/$c" "$c"
done

if [ -s "$WORK/Unspecified.list" ]; then
	fail "files outside every component: $(cat "$WORK/Unspecified.list")"
fi

for c in $COMPONENTS; do
	cat "$WORK/$c.list"
done | LC_ALL=C sort -u > "$WORK/union.list"

if ! diff "$WORK/all.list" "$WORK/union.list" > "$WORK/union.diff"; then
	fail "the components together are not the whole install: $(cat "$WORK/union.diff")"
fi

# A library file: the versioned names only; the unversioned link is the devel one.
for lib in client protobuf; do
	only "$lib" "versioned librr_$lib files" "^$LIB/librr_$lib\.([0-9.]+\.dylib|so\.[0-9.]+)$"

	if [ ! -s "$WORK/$lib.list" ]; then
		fail "$lib installs nothing"
	fi
done

for name in librr_client librr_protobuf; do
	if [ -e "$WORK/devel$LIB/$name.dylib" ] || [ -L "$WORK/devel$LIB/$name.dylib" ]; then
		has devel "$LIB/$name.dylib"
	else
		has devel "$LIB/$name.so"
	fi
done

has devel "$INC/ratchet/client/rr_client.h"
has devel "$INC/ratchet/abi/rr_ext.h"
has devel "$INC/ratchet/abi/rr_ext_hooks.h"
has devel "$LIB/pkgconfig/librr_client.pc"
has devel "$LIB/cmake/RatchetExt/RatchetExtConfig.cmake"
has devel "$BIN/ratchetize"
DEVEL="$INC/ratchet/(client|rr_protobuf)/[^/]+\.h|$INC/ratchet/abi/rr_ext(_hooks)?\.h"
DEVEL="$DEVEL|$LIB/librr_(client|protobuf)\.(so|dylib)|$LIB/pkgconfig/[^/]+\.pc"
DEVEL="$DEVEL|$LIB/cmake/RatchetExt/[^/]+|$BIN/ratchetize|.*/man1/ratchetize\.1"
only devel "the development files" "^($DEVEL)$"

has server "$BIN/rrd"
has server "$BIN/rr_certgen"
none server "a header, a static library or a pkg-config file" "\.(h|a|pc)$"
none server "a client library" "/librr_(client|protobuf)\."
none server "the extension kit" "(/ratchetize|/RatchetExt/)"

only internal "static libraries and headers" "\.(a|h)$"
none internal "the extension API headers" "/abi/rr_ext(_hooks)?\.h$"

if [ -s "$WORK/layout.list" ]; then
	fail "layout holds files, not only folders: $(cat "$WORK/layout.list")"
fi

if [ ! -d "$WORK/layout$PREFIX" ]; then
	fail "layout makes no folder"
fi

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS check(s) failed" >&2
	exit 1
fi

echo "PASS"
