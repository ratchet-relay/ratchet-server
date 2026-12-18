#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_install_pkg_config.sh <cmake> <build dir> <work dir> <prefix> <libdir> <includedir>
#            <version> <pkg-config> <cc> <cflags> <ldflags> <version file> <client soversion>
# Installs the build into a DESTDIR at its configured prefix and checks the pkg-config files of
# librr_client and librr_protobuf: version (the numbers), version_string (the text of the build's
# rr_version.txt), paths, and a program that compiles, links and runs
# with the flags they give. librr_client carries <client soversion> in its soname, and the program
# needs that name. <libdir> and <includedir> are full paths; <cflags> and <ldflags> are
# the flags the libraries were built with (sanitizers), split on spaces.
set -u

CMAKE=$1
BUILD=$2
WORK=$3
PREFIX=$4
LIBDIR=$5
INCLUDEDIR=$6
VERSION=$7
PKG_CONFIG=$8
CC=$9
CFLAGS=${10}
LDFLAGS=${11}
VERSION_STRING=$(cat "${12}") || exit 1
SOVERSION=${13}
DEST=$WORK/dest
unset PKG_CONFIG_SYSROOT_DIR
FAILS=0

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

# pc <args>: pkg-config that sees only the installed files, with paths as installed.
pc() {
	PKG_CONFIG_PATH='' PKG_CONFIG_LIBDIR=$DEST$LIBDIR/pkgconfig "$PKG_CONFIG" "$@"
}

# pc_dest <args>: pkg-config whose -I and -L flags point into the DESTDIR.
pc_dest() {
	PKG_CONFIG_SYSROOT_DIR=$DEST pc "$@"
}

# check_var <module> <variable> <want>
check_var() {
	local got
	got=$(pc --variable="$2" "$1") || fail "$1: pkg-config --variable=$2 failed"

	if [ "$got" != "$3" ]; then
		fail "$1: $2 is '$got', want '$3'"
	fi
}

# check_program <module> <source file>: compile, link and run the program with the module's flags.
check_program() {
	local flags exe=$WORK/$1
	flags=$(pc_dest --cflags --libs "$1") || {
		fail "$1: pkg-config --cflags --libs failed"
		return
	}

	# shellcheck disable=SC2086 # the flags are words
	"$CC" $CFLAGS -o "$exe" "$2" $flags -Wl,-rpath,"$DEST$LIBDIR" $LDFLAGS \
		> "$WORK/$1.cc.log" 2>&1 || {
		fail "$1: the program does not build with '$flags': $(cat "$WORK/$1.cc.log")"
		return
	}

	"$exe" > "$WORK/$1.run.log" 2>&1 \
		|| fail "$1: the program exited non-zero: $(cat "$WORK/$1.run.log")"
}

rm -rf "$WORK"
mkdir -p "$WORK"

DESTDIR=$DEST "$CMAKE" --install "$BUILD" --prefix "$PREFIX" > "$WORK/install.log" 2>&1 \
	|| fail "install exited non-zero: $(cat "$WORK/install.log")"

for module in librr_client librr_protobuf; do
	if [ ! -f "$DEST$LIBDIR/pkgconfig/$module.pc" ]; then
		fail "no $LIBDIR/pkgconfig/$module.pc in the DESTDIR"
		continue
	fi

	got=$(pc --modversion "$module") || fail "$module: pkg-config --modversion failed"

	if [ "$got" != "$VERSION" ]; then
		fail "$module: version is '$got', want '$VERSION'"
	fi

	check_var "$module" version_string "$VERSION_STRING"
	check_var "$module" libdir "$LIBDIR"
	check_var "$module" includedir "$INCLUDEDIR"
done

cat > "$WORK/client.c" << 'EOF'
#include <ratchet/client/rr_client.h>

int main(void)
{
	return rrc_version() == RRC_VERSION ? 0 : 1;
}
EOF

cat > "$WORK/protobuf.c" << 'EOF'
#include <ratchet/rr_protobuf/rr_protobuf_utf8.h>

int main(void)
{
	return rr_pb_utf8_valid((const uint8_t *) "ok", 2) ? 0 : 1;
}
EOF

check_program librr_client "$WORK/client.c"
check_program librr_protobuf "$WORK/protobuf.c"

# check_soname: the installed librr_client names itself with SOVERSION, and the program needs that.
check_soname() {
	local lib name got

	if [ "$(uname -s)" = Darwin ]; then
		name=librr_client.$SOVERSION.dylib
		lib=$DEST$LIBDIR/$name
		[ -f "$lib" ] || {
			fail "no $LIBDIR/$name in the DESTDIR"
			return
		}
		got=$(otool -D "$lib" | tail -n 1) || fail "otool -D $name failed"

		case "$got" in
			*/"$name") ;;
			*) fail "$name: install name is '$got', want .../$name" ;;
		esac

		otool -L "$WORK/librr_client" | grep -q "/$name " \
			|| fail "the program does not need $name: $(otool -L "$WORK/librr_client")"
		return
	fi

	command -v readelf > /dev/null || {
		fail "readelf is missing: the soname cannot be checked"
		return
	}
	name=librr_client.so.$SOVERSION
	lib=$DEST$LIBDIR/$name
	[ -f "$lib" ] || {
		fail "no $LIBDIR/$name in the DESTDIR"
		return
	}
	got=$(readelf -d "$lib" | sed -n 's/.*(SONAME).*\[\(.*\)\].*/\1/p')

	if [ "$got" != "$name" ]; then
		fail "$name: SONAME is '$got', want '$name'"
	fi

	readelf -d "$WORK/librr_client" | grep -q "(NEEDED).*\[$name\]" \
		|| fail "the program does not need $name: $(readelf -d "$WORK/librr_client" | grep NEEDED)"
}

check_soname

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS check(s) failed" >&2
	exit 1
fi

echo "PASS"
