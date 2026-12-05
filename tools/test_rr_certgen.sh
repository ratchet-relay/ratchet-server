#!/usr/bin/env bash
# Usage: test_rr_certgen.sh <rr_certgen> <work dir>
set -u

CERTGEN=$1
WORK=$2
FAILS=0

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

# expect_ok <what> <command...>: the command exits 0
expect_ok() {
	local what=$1
	shift
	"$@" > "$WORK/out.log" 2>&1 || { fail "$what (exit $?): $(cat "$WORK/out.log")"; }
}

# expect_fail <what> <message part> <command...>: the command exits non-zero and says the part
expect_fail() {
	local what=$1 part=$2
	shift 2
	if "$@" > "$WORK/out.log" 2>&1; then
		fail "$what: expected a failure"
	elif ! grep -q -- "$part" "$WORK/out.log"; then
		fail "$what: no '$part' in: $(cat "$WORK/out.log")"
	fi
}

rm -rf "$WORK"
mkdir -p "$WORK/etc/tls/ca" "$WORK/out"
ETC=$WORK/etc

openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -subj "/CN=test clients ca" \
	-keyout "$ETC/tls/ca/clients-ca.key" -out "$ETC/tls/clients-ca.crt" -days 30 \
	-addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign" 2> /dev/null
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -subj "/CN=test nodes ca" \
	-keyout "$WORK/nodes.key" -out "$ETC/tls/nodes-ca.crt" -days 30 2> /dev/null
chmod 600 "$ETC/tls/ca/clients-ca.key"

cat > "$ETC/rr.conf" <<EOF
[server]
peer_tls_ca = $ETC/tls/nodes-ca.crt
EOF

run() {
	"$CERTGEN" --ca-cert "$ETC/tls/clients-ca.crt" --ca-key "$ETC/tls/ca/clients-ca.key" \
		--server-ca "$ETC/tls/nodes-ca.crt" --config "$ETC/rr.conf" "$@"
}

ID=spiffe://rr.test/payments/api

expect_ok "help" "$CERTGEN" --help
expect_ok "version" "$CERTGEN" --version
expect_fail "no arguments" "required" "$CERTGEN"
expect_fail "unknown option" "unknown option" run --spiffe-id "$ID" --bogus
expect_fail "missing value" "needs a value" run --spiffe-id
expect_fail "not a spiffe id" "not a SPIFFE ID" run --spiffe-id https://example.org/a
expect_fail "no path" "not a SPIFFE ID" run --spiffe-id spiffe://rr.test
expect_fail "dot part" "may not be" run --spiffe-id spiffe://rr.test/a/../b
expect_fail "node name space" "/node/" run --spiffe-id spiffe://rr.test/node/7 \
	--out-dir "$WORK/out" --generate-key
expect_fail "node address" "/node/" run --spiffe-id spiffe://rr.test/node/db2.internal:7443 \
	--out-dir "$WORK/out" --generate-key
expect_ok "node later in the path" run --spiffe-id spiffe://rr.test/rr/node/7 --out-dir "$WORK/out"
expect_fail "bad days" "--days" run --spiffe-id "$ID" --days 0
expect_fail "csr and generate" "not both" run --spiffe-id "$ID" --csr x --generate-key

# The default mode prints the command and writes nothing.
expect_ok "default mode" run --spiffe-id "$ID" --out-dir "$WORK/out"
grep -q "openssl req -new" "$WORK/out.log" || fail "default mode prints no openssl command"
[ -z "$(ls "$WORK/out")" ] || fail "default mode wrote files"

# CSR mode. The request asks for another name: the certificate must carry only the given ID.
openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout "$WORK/svc.key" \
	-out "$WORK/svc.csr" -subj "/CN=svc" -addext "subjectAltName=URI:spiffe://evil.test/root" \
	2> /dev/null

expect_ok "csr" run --spiffe-id "$ID" --csr "$WORK/svc.csr" --out-dir "$WORK/out" --days 7
CERT=$WORK/out/api.crt
[ -f "$CERT" ] || fail "no certificate"
[ -f "$WORK/out/server-ca.crt" ] || fail "no server CA copy"
[ ! -e "$WORK/out/api.key" ] || fail "csr mode wrote a key"
openssl verify -purpose sslclient -CAfile "$ETC/tls/clients-ca.crt" "$CERT" > /dev/null 2>&1 \
	|| fail "the certificate does not verify as a client certificate"
TEXT=$(openssl x509 -in "$CERT" -noout -text)
echo "$TEXT" | grep -q "URI:$ID" || fail "the ID is not the URI name"
echo "$TEXT" | grep -q "evil.test" && fail "the name of the request leaked into the certificate"
echo "$TEXT" | grep -q "CA:FALSE" || fail "the certificate may be a CA"
echo "$TEXT" | grep -q "TLS Web Client Authentication" || fail "no client auth usage"
echo "$TEXT" | grep -q "TLS Web Server Authentication" && fail "server auth on a client certificate"
openssl x509 -in "$CERT" -noout -checkend $((8 * 86400)) > /dev/null 2>&1 \
	&& fail "validity is longer than --days 7"

expect_fail "existing file" "exists" run --spiffe-id "$ID" --csr "$WORK/svc.csr" --out-dir "$WORK/out"
expect_ok "force" run --spiffe-id "$ID" --csr "$WORK/svc.csr" --out-dir "$WORK/out" --force

# A request that was changed after signing is refused.
awk 'NR == 3 { c = substr($0, 1, 1); $0 = (c == "A" ? "B" : "A") substr($0, 2) } { print }' \
	"$WORK/svc.csr" > "$WORK/bad.csr"
expect_fail "bad csr" "not valid" run --spiffe-id "$ID" --csr "$WORK/bad.csr" --out-dir "$WORK/out2"
expect_fail "missing csr" "not found" run --spiffe-id "$ID" --csr "$WORK/none.csr" --out-dir "$WORK/out2"

# --generate-key makes the key too and warns about it.
expect_ok "generate" run --spiffe-id spiffe://rr.test/reports/job --generate-key \
	--out-dir "$WORK/out3"
grep -q "now on this host" "$WORK/out.log" || fail "no warning about the key"
[ -f "$WORK/out3/job.key" ] && [ -f "$WORK/out3/job.crt" ] || fail "generate wrote no files"
MODE=$(stat -c %a "$WORK/out3/job.key" 2> /dev/null || stat -f %Lp "$WORK/out3/job.key")
[ "$MODE" = 600 ] || fail "key mode is $MODE"
openssl verify -purpose sslclient -CAfile "$ETC/tls/clients-ca.crt" "$WORK/out3/job.crt" \
	> /dev/null 2>&1 || fail "generated certificate does not verify"
A=$(openssl x509 -in "$WORK/out3/job.crt" -noout -pubkey)
B=$(openssl pkey -in "$WORK/out3/job.key" -pubout)
[ "$A" = "$B" ] || fail "the key does not match the certificate"

# The CA key must be private.
chmod 644 "$ETC/tls/ca/clients-ca.key"
expect_fail "open CA key" "must not be readable" run --spiffe-id "$ID" --csr "$WORK/svc.csr" \
	--out-dir "$WORK/out4"
chmod 600 "$ETC/tls/ca/clients-ca.key"

# An empty peer_tls_ca gives a warning.
sed 's/^peer_tls_ca.*/peer_tls_ca =/' "$ETC/rr.conf" > "$ETC/shared.conf"
expect_ok "shared ca" "$CERTGEN" --ca-cert "$ETC/tls/clients-ca.crt" \
	--ca-key "$ETC/tls/ca/clients-ca.key" --server-ca "$ETC/tls/nodes-ca.crt" \
	--config "$ETC/shared.conf" --spiffe-id "$ID" --csr "$WORK/svc.csr" --out-dir "$WORK/out5"
grep -q "share one CA" "$WORK/out.log" || fail "no warning for a shared CA"

# No config: the certificate is made, and only the peer_tls_ca warning is skipped.
expect_ok "no config" "$CERTGEN" --ca-cert "$ETC/tls/clients-ca.crt" \
	--ca-key "$ETC/tls/ca/clients-ca.key" --server-ca "$ETC/tls/nodes-ca.crt" \
	--config "$WORK/none.conf" --spiffe-id "$ID" --csr "$WORK/svc.csr" --out-dir "$WORK/out6"
[ -f "$WORK/out6/api.crt" ] || fail "no certificate without a config"

# Command node: a node certificate with the address of the node as its only name.
cp "$WORK/nodes.key" "$ETC/tls/ca/nodes-ca.key"
chmod 600 "$ETC/tls/ca/nodes-ca.key"

node() {
	"$CERTGEN" node --ca-cert "$ETC/tls/nodes-ca.crt" --ca-key "$ETC/tls/ca/nodes-ca.key" "$@"
}

expect_fail "node no host" "--host is required" node --port 7443 --domain rr.test
expect_fail "node no port" "--port is required" node --host db1 --domain rr.test
expect_fail "node no domain" "--domain is required" node --host db1 --port 7443
expect_fail "node spiffe id" "--spiffe-id is for client" node --host db1 --port 7443 \
	--domain rr.test --spiffe-id spiffe://rr.test/node/db1:7443
expect_fail "client takes no host" "belong to the command node" run --spiffe-id "$ID" --host db1
expect_fail "node port zero" "1 to 65535" node --host db1 --port 0 --domain rr.test
expect_fail "node port large" "1 to 65535" node --host db1 --port 65536 --domain rr.test
expect_fail "node port leading zero" "1 to 65535" node --host db1 --port 07443 --domain rr.test
expect_fail "node port text" "1 to 65535" node --host db1 --port 74x3 --domain rr.test
expect_fail "node host chars" "not allowed" node --host "db 1" --port 7443 --domain rr.test
expect_fail "node host slash" "not allowed" node --host db1/x --port 7443 --domain rr.test
expect_fail "node host any" "0.0.0.0" node --host 0.0.0.0 --port 7443 --domain rr.test
expect_fail "node host v6 any" "not a node address" node --host :: --port 7443 --domain rr.test
expect_fail "node host v6 chars" "not an IPv6" node --host 1::g --port 7443 --domain rr.test
# A host is at most 253 bytes, the DNS limit. A name is at most 64 bytes, the X.509 limit of a CN.
long_host() {
	printf 'a%.0s' $(seq 1 "$1")
}

expect_fail "node host long" "253 bytes" node --host "$(long_host 254)" --port 7443 \
	--domain rr.test
expect_fail "name long" "64 bytes" run --spiffe-id "$ID" --name "$(long_host 65)"
expect_fail "node domain chars" "--domain" node --host db1 --port 7443 --domain "rr/test"

# The default mode prints the command with the same arguments and writes nothing.
expect_ok "node default mode" node --host db1 --port 7443 --domain rr.test --out-dir "$WORK/nout"
grep -q "node --host db1 --port 7443 --domain rr.test --csr" "$WORK/out.log" \
	|| fail "node default mode prints no rerun command"
[ ! -e "$WORK/nout" ] || fail "node default mode wrote files"

check_node_cert() {
	local cert=$1 uri=$2 text
	openssl verify -purpose sslserver -CAfile "$ETC/tls/nodes-ca.crt" "$cert" > /dev/null 2>&1 \
		|| fail "$cert does not verify for server use"
	openssl verify -purpose sslclient -CAfile "$ETC/tls/nodes-ca.crt" "$cert" > /dev/null 2>&1 \
		|| fail "$cert does not verify for client use"
	text=$(openssl x509 -in "$cert" -noout -text)
	[ "$(echo "$text" | grep -c 'URI:')" = 1 ] || fail "$cert has not exactly one URI name"
	[ "$(echo "$text" | sed -n 's/^.*URI://p')" = "$uri" ] || fail "$cert has not the name $uri"
	echo "$text" | grep -q "CA:FALSE" || fail "$cert may be a CA"
	echo "$text" | grep -q "Digital Signature" || fail "$cert has no digitalSignature"
	echo "$text" | grep -q "ecdsa-with-SHA256" || fail "$cert is not signed with ECDSA-SHA256"
	echo "$text" | grep -q "prime256v1" || fail "$cert is not P-256"
}

expect_ok "node generate" node --host db1.internal --port 7443 --domain rr.test --generate-key \
	--out-dir "$WORK/nout"
N=$WORK/nout/node-db1.internal-7443
[ -f "$N.crt" ] && [ -f "$N.key" ] || fail "node generate wrote no files"
check_node_cert "$N.crt" "spiffe://rr.test/node/db1.internal:7443"
A=$(openssl x509 -in "$N.crt" -noout -pubkey)
B=$(openssl pkey -in "$N.key" -pubout)
[ "$A" = "$B" ] || fail "the node key does not match the node certificate"
MODE=$(stat -c %a "$N.key" 2> /dev/null || stat -f %Lp "$N.key")
[ "$MODE" = 600 ] || fail "node key mode is $MODE"
[ ! -e "$WORK/nout/server-ca.crt" ] || fail "node mode copied a CA"

# CSR mode: the name comes from the arguments, not from the request.
expect_ok "node csr" node --host db2 --port 7444 --domain rr.test --csr "$WORK/svc.csr" \
	--out-dir "$WORK/nout"
check_node_cert "$WORK/nout/node-db2-7444.crt" "spiffe://rr.test/node/db2:7444"
openssl x509 -in "$WORK/nout/node-db2-7444.crt" -noout -text | grep -q "evil.test" \
	&& fail "the name of the request leaked into the node certificate"
expect_fail "node existing file" "exists" node --host db2 --port 7444 --domain rr.test \
	--csr "$WORK/svc.csr" --out-dir "$WORK/nout"
expect_ok "node force" node --host db2 --port 7444 --domain rr.test --csr "$WORK/svc.csr" \
	--out-dir "$WORK/nout" --force

# An IPv6 host is put in brackets in the name.
expect_ok "node v6" node --host ::1 --port 7445 --domain rr.test --generate-key --out-dir "$WORK/nout"
check_node_cert "$WORK/nout/node---1-7445.crt" "spiffe://rr.test/node/[::1]:7445"

# node-HOST-PORT is kept up to 64 bytes. A longer one becomes node-HASH-PORT.
H54=$(long_host 54)
expect_ok "node name 64 bytes" node --host "$H54" --port 7443 --domain rr.test --generate-key \
	--out-dir "$WORK/nlong"
check_node_cert "$WORK/nlong/node-$H54-7443.crt" "spiffe://rr.test/node/$H54:7443"

hashed_name() {
	echo "node-$(printf '%s' "$1:$2" | openssl dgst -sha256 -r | cut -c1-16)-$2"
}

H55=$(long_host 55)
N55=$(hashed_name "$H55" 7443)
expect_ok "node name 65 bytes" node --host "$H55" --port 7443 --domain rr.test --generate-key \
	--out-dir "$WORK/nlong"
check_node_cert "$WORK/nlong/$N55.crt" "spiffe://rr.test/node/$H55:7443"

H253=$(long_host 253)
N253=$(hashed_name "$H253" 65535)
expect_ok "node host 253 default mode" node --host "$H253" --port 65535 --domain rr.test
grep -q -- "-keyout $N253.key -out $N253.csr -subj \"/CN=$N253\"" "$WORK/out.log" \
	|| fail "node default mode does not print the hashed name"
expect_ok "node host 253" node --host "$H253" --port 65535 --domain rr.test --generate-key \
	--out-dir "$WORK/nlong"
check_node_cert "$WORK/nlong/$N253.crt" "spiffe://rr.test/node/$H253:65535"
openssl x509 -in "$WORK/nlong/$N253.crt" -noout -subject | grep -q "CN *= *$N253$" \
	|| fail "the CN of the long host certificate is not $N253"

# The CA key must be private.
chmod 644 "$ETC/tls/ca/nodes-ca.key"
expect_fail "node open CA key" "must not be readable" node --host db3 --port 7446 --domain rr.test \
	--generate-key --out-dir "$WORK/nout2"
chmod 600 "$ETC/tls/ca/nodes-ca.key"

if [ "$FAILS" -ne 0 ]; then
	echo "rr_certgen: $FAILS check(s) failed" >&2
	exit 1
fi

echo "rr_certgen: all tests passed"
