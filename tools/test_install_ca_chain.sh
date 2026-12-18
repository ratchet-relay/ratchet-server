#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_install_ca_chain.sh <cmake> <build dir> <work dir> <prefix> <config dir> <rrd>
#   <rr_certgen> <rr_topic>
# Installs into a DESTDIR and checks that a client certificate under an intermediate made by
# rr_certgen intermediate, with the client CA the installer made, connects to rrd.
set -u

CMAKE=$1
BUILD=$2
WORK=$3
PREFIX=$4
CONF_DIR=$5
RRD=$6
CERTGEN=$7
TOPIC=$8
FAILS=0
RRD_PID=

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

stop_rrd() {
	if [ -n "$RRD_PID" ]; then
		kill "$RRD_PID" 2> /dev/null
		wait "$RRD_PID" 2> /dev/null
		RRD_PID=
	fi
}

trap stop_rrd EXIT

# etc_of <destdir>: the config folder of the install in that DESTDIR.
etc_of() {
	case $CONF_DIR in
		/*) echo "$1$CONF_DIR" ;;
		*) echo "$1$PREFIX/$CONF_DIR" ;;
	esac
}

# install_into <destdir>: install the build there; the output goes to <destdir>.log.
install_into() {
	DESTDIR=$1 "$CMAKE" --install "$BUILD" --prefix "$PREFIX" > "$1.log" 2>&1 \
		|| { echo "FAIL: install into $1: $(cat "$1.log")" >&2; exit 1; }
}

pathlen_of() {
	openssl x509 -in "$1" -noout -ext basicConstraints | grep -Eo 'pathlen:[0-9]+'
}

# one_basic_constraints <CA file>: the CA has exactly one Basic Constraints extension.
one_basic_constraints() {
	local n
	n=$(openssl x509 -in "$1" -noout -text | grep -c 'X509v3 Basic Constraints')
	[ "$n" = 1 ] || fail "$1 has $n Basic Constraints extensions, not 1"
}

rm -rf "$WORK"
mkdir -p "$WORK"
# Our own config: OpenSSL 1.1.1 would add its default v3_ca Basic Constraints to ours.
printf '%s\n' '[req]' 'distinguished_name = dn' 'x509_extensions = ca_ext' '[dn]' '[ca_ext]' \
	'subjectKeyIdentifier = hash' 'authorityKeyIdentifier = keyid:always' > "$WORK/ca.cnf"

# A fresh install: the client CA allows one intermediate, the node CA none.
A=$WORK/a
install_into "$A"
ETC=$(etc_of "$A")
[ "$(pathlen_of "$ETC/tls/clients-ca.pem")" = pathlen:1 ] \
	|| fail "client CA: $(pathlen_of "$ETC/tls/clients-ca.pem")"
[ "$(pathlen_of "$ETC/tls/nodes-ca.pem")" = pathlen:0 ] \
	|| fail "node CA: $(pathlen_of "$ETC/tls/nodes-ca.pem")"
grep -q "has pathlen:" "$A.log" && fail "a fresh install warned about pathlen"
one_basic_constraints "$ETC/tls/clients-ca.pem"
one_basic_constraints "$ETC/tls/nodes-ca.pem"

ID=spiffe://example.org/ui/alice
PORT=$((20000 + RANDOM % 20000))
cat > "$ETC/rr.conf" << EOF
[server]
listen_addr = 127.0.0.1
listen_port = $PORT
tls_cert = $ETC/tls/server.pem
tls_key = $ETC/tls/server.key
tls_ca = $ETC/tls/clients-ca.pem
peer_tls_ca = $ETC/tls/nodes-ca.pem
pid_file =


[security]
kek_path = $ETC/keys/kek.bin
admin_principal = $ID


[logging]
level = info
file = rrd.log
EOF

# The service makes the intermediate key and request; the admin signs it with the installed CA.
I=$WORK/int
mkdir -p "$I"
(umask 077 && openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
	-keyout "$I/ui.key" -out "$I/ui.csr" -subj "/CN=ui" 2> /dev/null)
"$CERTGEN" intermediate --ca-cert="$ETC/tls/clients-ca.pem" --ca-key="$ETC/tls/ca/clients-ca.key" \
	--config="$ETC/rr.conf" --csr="$I/ui.csr" --name=ui-int --domain=example.org --days=2 \
	--out-dir="$I" > "$WORK/int.log" 2>&1 || fail "intermediate: $(cat "$WORK/int.log")"
"$CERTGEN" --ca-cert="$I/ui-int.crt" --ca-key="$I/ui.key" --server-ca="$ETC/tls/nodes-ca.pem" \
	--config="$ETC/rr.conf" --spiffe-id="$ID" --generate-key --out-dir="$I/alice" --days=1 \
	> "$WORK/leaf.log" 2>&1 || fail "leaf: $(cat "$WORK/leaf.log")"
cat "$I/alice/alice.crt" "$I/ui-int.crt" > "$I/alice/alice-chain.crt"

# Start rrd; a port that another process holds makes it exit, so try another.
DATA=$WORK/data
for _ in 1 2 3 4 5; do
	rm -rf "$DATA"
	mkdir -p "$DATA"
	sed -i.bak "s/^listen_port = .*/listen_port = $PORT/" "$ETC/rr.conf"
	"$RRD" --config "$ETC/rr.conf" -D "$DATA" > "$WORK/rrd.out" 2>&1 &
	RRD_PID=$!
	for _ in $(seq 1 400); do
		grep -Eq "rrd\)? ready" "$DATA/rrd.log" 2> /dev/null && break
		kill -0 "$RRD_PID" 2> /dev/null || break
		sleep 0.05
	done
	grep -Eq "rrd\)? ready" "$DATA/rrd.log" 2> /dev/null && break
	stop_rrd
	PORT=$((20000 + RANDOM % 20000))
done

if [ -z "$RRD_PID" ]; then
	echo "FAIL: rrd did not start: $(cat "$WORK/rrd.out" "$DATA/rrd.log" 2> /dev/null)" >&2
	exit 1
fi

# topic <cert file>: list topics as the leaf.
topic() {
	"$TOPIC" list-topics --cert="$1" --key="$I/alice/alice.key" --ca="$ETC/tls/nodes-ca.pem" \
		--host=127.0.0.1 --port="$PORT" --timeout=5 > "$WORK/topic.log" 2>&1
}

topic "$I/alice/alice-chain.crt" || fail "leaf under the intermediate: $(cat "$WORK/topic.log")"
topic "$I/alice/alice.crt" && fail "a leaf without its intermediate connected"
stop_rrd

# An install that keeps a client CA with pathlen:0 warns and leaves it alone.
B=$WORK/b
OLD=$(etc_of "$B")
mkdir -p "$OLD/tls/ca"
openssl req -x509 -config "$WORK/ca.cnf" -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
	-subj "/CN=old client ca" -keyout "$OLD/tls/ca/clients-ca.key" \
	-out "$OLD/tls/clients-ca.pem" -days 2 \
	-addext "basicConstraints=critical,CA:TRUE,pathlen:0" \
	-addext "keyUsage=critical,keyCertSign,cRLSign" 2> /dev/null
BEFORE=$(openssl x509 -in "$OLD/tls/clients-ca.pem" -noout -fingerprint)
install_into "$B"
tr -s ' \n' ' ' < "$B.log" | grep -q "has pathlen:0, and a new one would have pathlen:1" \
	|| fail "no warning on a kept pathlen:0 CA: $(cat "$B.log")"
tr -s ' \n' ' ' < "$B.log" | grep -q "Replace a client CA that allows no intermediate" \
	|| fail "the warning does not point to the README"
[ "$(openssl x509 -in "$OLD/tls/clients-ca.pem" -noout -fingerprint)" = "$BEFORE" ] \
	|| fail "the kept CA was replaced"

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS failure(s)" >&2
	exit 1
fi

[ -n "${RR_TEST_KEEP:-}" ] || rm -rf "$WORK"
echo "install_ca_chain: ok"
