#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_cli_rules.sh <version file> <work dir> <config file> <name>=<path>...
#
# Every shipped tool follows the command-line rules in CLAUDE.md: -v and --version print
# "<tool> <version>" with the text of the build's rr_version.txt, -h and --help exit 0, an unknown
# option exits 2, --opt=VALUE and --opt VALUE do the same, and --opt -x is refused. A tool that
# connects exits 1 when --cert cannot be read and 3 when the node does not answer. Each tool has one
# row below; the cli_parser check fails when a tool has none. A row of a tool whose path is not
# given (rr_bench without RR_BENCH) is skipped.
set -u

VERSION=$(cat "$1") || exit 1
WORK=$2
CONF=$3
shift 3
TOOLS=("$@")
FAILS=0
RUNS=0
SEEN=" "

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

path_of() {
	local entry

	for entry in "${TOOLS[@]}"; do
		if [ "${entry%%=*}" = "$1" ]; then
			printf '%s' "${entry#*=}"
			return 0
		fi
	done

	return 1
}

# run <out file> <command...>: the exit code of the command, its output in the file.
run() {
	local out=$1
	shift
	"$@" > "$out" 2>&1
}

CONN=(--port=1 --cert="$WORK/none.crt" --key="$WORK/none.key" --ca="$WORK/none.crt" --timeout=1)

# row <name> <command or -> <long option> <value> <more args...>; a tool may have more rows.
row() {
	local name=$1 cmd=$2 opt=$3 value=$4 tool got want
	shift 4

	tool=$(path_of "$name") || return 0
	case $SEEN in
		*" $name "*) ;;
		*) RUNS=$((RUNS + 1)) SEEN="$SEEN$name " ;;
	esac
	local sub=()
	[ "$cmd" = - ] || sub=("$cmd")

	for flag in -v --version; do
		run "$WORK/out" "$tool" "$flag"
		got=$?
		want="$name $VERSION"
		if [ "$got" -ne 0 ] || [ "$(head -n 1 "$WORK/out")" != "$want" ]; then
			fail "$name $flag: exit $got, '$(head -n 1 "$WORK/out")', wanted '$want'"
		fi
	done

	for flag in -h --help; do
		run "$WORK/out" "$tool" "$flag"
		got=$?
		if [ "$got" -ne 0 ] || ! grep -qi "usage" "$WORK/out"; then
			fail "$name $flag: exit $got: $(head -n 2 "$WORK/out")"
		fi
	done

	run "$WORK/out" "$tool" ${sub[@]+"${sub[@]}"} --no-such-option "$@"
	got=$?
	[ "$got" -eq 2 ] || fail "$name --no-such-option: exit $got, wanted 2"

	run "$WORK/eq" "$tool" ${sub[@]+"${sub[@]}"} "--$opt=$value" "$@"
	want=$?
	run "$WORK/sp" "$tool" ${sub[@]+"${sub[@]}"} "--$opt" "$value" "$@"
	got=$?

	if [ "$got" -ne "$want" ] || ! cmp -s "$WORK/eq" "$WORK/sp"; then
		fail "$name: --$opt=$value (exit $want) and --$opt $value (exit $got) differ: $(head -n 2 "$WORK/sp")"
	fi

	if grep -q "takes a value" "$WORK/eq"; then
		fail "$name --$opt=$value was refused: $(head -n 2 "$WORK/eq")"
	fi

	run "$WORK/out" "$tool" ${sub[@]+"${sub[@]}"} "--$opt" -x "$@"
	got=$?
	if [ "$got" -ne 2 ] || ! grep -q -- "--$opt takes a value: write --$opt=VALUE" "$WORK/out"; then
		fail "$name --$opt -x: exit $got, wanted 2 and the = form: $(head -n 2 "$WORK/out")"
	fi
}

# conn_row <name> <command or -> <args...>: an unreadable --cert exits 1, a closed port exits 3.
conn_row() {
	local name=$1 cmd=$2 tool got
	shift 2

	tool=$(path_of "$name") || return 0
	local sub=()
	[ "$cmd" = - ] || sub=("$cmd")

	run "$WORK/out" "$tool" ${sub[@]+"${sub[@]}"} "${CONN[@]}" "$@"
	got=$?
	if [ "$got" -ne 1 ] || ! grep -q "cannot read the file (--cert = $WORK/none.crt)" "$WORK/out"; then
		fail "$name with no --cert file: exit $got, wanted 1: $(head -n 2 "$WORK/out")"
	fi

	run "$WORK/out" "$tool" ${sub[@]+"${sub[@]}"} "${CLOSED[@]}" "$@"
	got=$?
	if [ "$got" -ne 3 ] || ! grep -q "cannot connect" "$WORK/out"; then
		fail "$name to a closed port: exit $got, wanted 3: $(head -n 2 "$WORK/out")"
	fi
}

rm -rf "$WORK"
mkdir -p "$WORK"
cd "$WORK" || exit 1

openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -subj /CN=cli-rules \
	-days 1 -keyout "$WORK/c.key" -out "$WORK/c.crt" > /dev/null 2>&1 || fail "openssl req"
CLOSED=(--port=1 --cert="$WORK/c.crt" --key="$WORK/c.key" --ca="$WORK/c.crt" --timeout=1)

RRD_PATH=$(path_of rrd) && export RR_CTL_RRD=$RRD_PATH

row rrd - config "$CONF" --check
row rr_ctl - config "$CONF" check-config
row rr_certgen - spiffe-id spiffe://rr.test/svc
row ratchetize - hooks bogus my_ext
row rr_topic list-topics host 127.0.0.1 "${CONN[@]}"
row rr_acl drop-principal host 127.0.0.1 "${CONN[@]}" spiffe://rr.test/svc
row rr_protobuf list-schemas host 127.0.0.1 "${CONN[@]}" orders
row rr_publish - host 127.0.0.1 "${CONN[@]}" --id=00000000-0000-0000-0000-000000000001 \
	--value=x orders
row rr_publish - header trace-id:abc "${CONN[@]}" --id=00000000-0000-0000-0000-000000000001 \
	--value=x orders
row rr_health - host 127.0.0.1 "${CONN[@]}"
row rr_cluster list-groups host 127.0.0.1 "${CONN[@]}"
row release_rehearsal up key-file "$WORK/none.key"
row rr_bench compare metric commit_p50 "$WORK/none-a.json" "$WORK/none-b.json"
row rr_bench publish client library --topic=orders "${CONN[@]}"

conn_row rr_topic list-topics
conn_row rr_acl drop-principal spiffe://rr.test/svc
conn_row rr_protobuf list-schemas orders
conn_row rr_publish - --id=00000000-0000-0000-0000-000000000001 --value=x orders
conn_row rr_health -
conn_row rr_cluster list-groups

[ "$RUNS" -eq "${#TOOLS[@]}" ] || fail "$RUNS rows ran for ${#TOOLS[@]} tools: a tool has no row"

if [ "$FAILS" -ne 0 ]; then
	echo "cli_rules: $FAILS failures" >&2
	exit 1
fi

echo "cli_rules: ok ($RUNS tools)"
