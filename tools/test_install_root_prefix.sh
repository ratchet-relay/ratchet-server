#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_install_root_prefix.sh <cmake> <build dir> <work dir> <config dir> <bin dir> <keys>
# Installs the build with the prefix "/" into a DESTDIR, from an empty working folder, and checks
# that nothing lands in that folder and that every path that the install writes into
# rr.conf.example, rr_certgen, rr_ctl and ratchetize is absolute. <keys> is ON when the install
# makes the KEK: it must then be in the config folder.
set -u

CMAKE=$1
BUILD=$2
WORK=$3
CONF_DIR=$4
BIN_DIR=$5
KEYS=$6
DEST=$WORK/dest
FAILS=0

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

# under_root <dir>: <dir> of an install with the prefix "/".
under_root() {
	case $1 in
		/*) echo "$1" ;;
		*) echo "/$1" ;;
	esac
}

rm -rf "$WORK"
mkdir -p "$WORK/cwd" "$DEST"

(cd "$WORK/cwd" && DESTDIR=$DEST "$CMAKE" --install "$BUILD" --prefix / > "$WORK/install.log" 2>&1) \
	|| fail "install exited non-zero: $(cat "$WORK/install.log")"

LEFT=$(find "$WORK/cwd" -mindepth 1)
[ -z "$LEFT" ] || fail "the install wrote into its working folder: $LEFT"

ETC=$(under_root "$CONF_DIR")
BIN=$(under_root "$BIN_DIR")
CONF=$DEST$ETC/rr.conf.example

if [ ! -f "$CONF" ]; then
	fail "no $ETC/rr.conf.example in the DESTDIR"
else
	KEK=$(sed -n 's/^kek_path = //p' "$CONF")
	[ "$KEK" = "$ETC/keys/kek.bin" ] || fail "rr.conf.example has kek_path = $KEK"

	for key in tls_cert tls_key tls_ca peer_tls_ca pid_file extension_path file; do
		value=$(sed -n "s/^$key = //p" "$CONF")

		case $value in
			/*) ;;
			*) fail "rr.conf.example has a relative $key = $value" ;;
		esac
	done
fi

for tool in rr_certgen rr_ctl ratchetize; do
	if [ ! -f "$DEST$BIN/$tool" ]; then
		fail "no $BIN/$tool in the DESTDIR"
		continue
	fi

	# The paths baked in are the quoted values of the first lines, as SYSCONF_DIR='/etc/ratchet'.
	RELATIVE=$(sed -n '1,15p' "$DEST$BIN/$tool" | grep -E "^[A-Za-z_]+='[^/0-9'][^']*'$" \
		| grep -viE "^version=")
	[ -z "$RELATIVE" ] || fail "$tool has a relative path: $RELATIVE"
done

if [ "$KEYS" = ON ] && [ ! -f "$DEST$ETC/keys/kek.bin" ]; then
	fail "the install made no $ETC/keys/kek.bin"
fi

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS check(s) failed" >&2
	exit 1
fi

echo "PASS"
