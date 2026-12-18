#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_rr_certgen.sh <rr_certgen> <work dir> <rr_topic>
set -u

CERTGEN=$1
WORK=$2
TOPIC=$3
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

# expect_exit <what> <code> <message part> <command...>: the command exits with code and says the part
expect_exit() {
	local what=$1 code=$2 part=$3 rc=0
	shift 3
	"$@" > "$WORK/out.log" 2>&1 || rc=$?
	if [ "$rc" -ne "$code" ]; then
		fail "$what: exit $rc, expected $code: $(cat "$WORK/out.log")"
	elif ! grep -q -- "$part" "$WORK/out.log"; then
		fail "$what: no '$part' in: $(cat "$WORK/out.log")"
	fi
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

# one_basic_constraints <CA file>: the CA has exactly one Basic Constraints extension.
one_basic_constraints() {
	local n
	n=$(openssl x509 -in "$1" -noout -text | grep -c 'X509v3 Basic Constraints')
	[ "$n" = 1 ] || fail "$1 has $n Basic Constraints extensions, not 1"
}

rm -rf "$WORK"
mkdir -p "$WORK/etc/tls/ca" "$WORK/out"
ETC=$WORK/etc
# Our own config: OpenSSL 1.1.1 would add its default v3_ca Basic Constraints to ours.
printf '%s\n' '[req]' 'distinguished_name = dn' 'x509_extensions = ca_ext' '[dn]' '[ca_ext]' \
	'subjectKeyIdentifier = hash' 'authorityKeyIdentifier = keyid:always' > "$WORK/ca.cnf"

openssl req -x509 -config "$WORK/ca.cnf" -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
	-subj "/CN=test clients ca" -keyout "$ETC/tls/ca/clients-ca.key" \
	-out "$ETC/tls/clients-ca.crt" -days 30 \
	-addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign" 2> /dev/null
openssl req -x509 -config "$WORK/ca.cnf" -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
	-subj "/CN=test nodes ca" -keyout "$WORK/nodes.key" -out "$ETC/tls/nodes-ca.crt" -days 30 \
	-addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign" 2> /dev/null
one_basic_constraints "$ETC/tls/clients-ca.crt"
one_basic_constraints "$ETC/tls/nodes-ca.crt"
chmod 600 "$ETC/tls/ca/clients-ca.key"

cat > "$ETC/rr.conf" <<EOF
[server]
peer_tls_ca = $ETC/tls/nodes-ca.crt
EOF

run() {
	"$CERTGEN" --ca-cert="$ETC/tls/clients-ca.crt" --ca-key="$ETC/tls/ca/clients-ca.key" \
		--server-ca="$ETC/tls/nodes-ca.crt" --config="$ETC/rr.conf" "$@"
}

ID=spiffe://rr.test/payments/api

expect_ok "help" "$CERTGEN" --help
expect_ok "version" "$CERTGEN" --version
expect_fail "no arguments" "required" "$CERTGEN"
expect_fail "unknown option" "unknown option" run --spiffe-id="$ID" --bogus
expect_fail "missing value" "needs a value" run --spiffe-id
expect_fail "not a spiffe id" "not a SPIFFE ID" run --spiffe-id=https://example.org/a
expect_fail "no path" "not a SPIFFE ID" run --spiffe-id=spiffe://rr.test
expect_fail "dot part" "may not be" run --spiffe-id=spiffe://rr.test/a/../b
expect_fail "node name space" "/node/" run --spiffe-id=spiffe://rr.test/node/7 \
	--out-dir="$WORK/out" --generate-key
expect_fail "node address" "/node/" run --spiffe-id=spiffe://rr.test/node/db2.internal:7443 \
	--out-dir="$WORK/out" --generate-key
expect_ok "node later in the path" run --spiffe-id=spiffe://rr.test/rr/node/7 --out-dir="$WORK/out"
expect_fail "bad days" "--days" run --spiffe-id="$ID" --days=0
expect_fail "csr and generate" "not both" run --spiffe-id="$ID" --csr=x --generate-key

# The default mode prints the command and writes nothing.
expect_ok "default mode" run --spiffe-id="$ID" --out-dir="$WORK/out"
grep -q "openssl req -new" "$WORK/out.log" || fail "default mode prints no openssl command"
[ -z "$(ls "$WORK/out")" ] || fail "default mode wrote files"

# CSR mode. The request asks for another name: the certificate must carry only the given ID.
openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout "$WORK/svc.key" \
	-out "$WORK/svc.csr" -subj "/CN=svc" -addext "subjectAltName=URI:spiffe://evil.test/root" \
	2> /dev/null

expect_ok "csr" run --spiffe-id="$ID" --csr="$WORK/svc.csr" --out-dir="$WORK/out" --days=7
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
	&& fail "validity is longer than --days=7"

expect_fail "existing file" "exists" run --spiffe-id="$ID" --csr="$WORK/svc.csr" --out-dir="$WORK/out"
expect_ok "force" run --spiffe-id="$ID" --csr="$WORK/svc.csr" --out-dir="$WORK/out" --force

# A request that was changed after signing is refused.
awk 'NR == 3 { c = substr($0, 1, 1); $0 = (c == "A" ? "B" : "A") substr($0, 2) } { print }' \
	"$WORK/svc.csr" > "$WORK/bad.csr"
expect_fail "bad csr" "not valid" run --spiffe-id="$ID" --csr="$WORK/bad.csr" --out-dir="$WORK/out2"
expect_fail "missing csr" "not found" run --spiffe-id="$ID" --csr="$WORK/none.csr" --out-dir="$WORK/out2"

# --generate-key makes the key too and warns about it.
expect_ok "generate" run --spiffe-id=spiffe://rr.test/reports/job --generate-key \
	--out-dir="$WORK/out3"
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
expect_fail "open CA key" "must not be readable" run --spiffe-id="$ID" --csr="$WORK/svc.csr" \
	--out-dir="$WORK/out4"
chmod 600 "$ETC/tls/ca/clients-ca.key"

# An empty peer_tls_ca gives a warning.
sed 's/^peer_tls_ca.*/peer_tls_ca =/' "$ETC/rr.conf" > "$ETC/shared.conf"
expect_ok "shared ca" "$CERTGEN" --ca-cert="$ETC/tls/clients-ca.crt" \
	--ca-key="$ETC/tls/ca/clients-ca.key" --server-ca="$ETC/tls/nodes-ca.crt" \
	--config="$ETC/shared.conf" --spiffe-id="$ID" --csr="$WORK/svc.csr" --out-dir="$WORK/out5"
grep -q "share one CA" "$WORK/out.log" || fail "no warning for a shared CA"

# No config: the certificate is made, and only the peer_tls_ca warning is skipped.
expect_ok "no config" "$CERTGEN" --ca-cert="$ETC/tls/clients-ca.crt" \
	--ca-key="$ETC/tls/ca/clients-ca.key" --server-ca="$ETC/tls/nodes-ca.crt" \
	--config="$WORK/none.conf" --spiffe-id="$ID" --csr="$WORK/svc.csr" --out-dir="$WORK/out6"
[ -f "$WORK/out6/api.crt" ] || fail "no certificate without a config"

# Command node: a node certificate with the address of the node as its only name.
cp "$WORK/nodes.key" "$ETC/tls/ca/nodes-ca.key"
chmod 600 "$ETC/tls/ca/nodes-ca.key"

node() {
	"$CERTGEN" node --ca-cert="$ETC/tls/nodes-ca.crt" --ca-key="$ETC/tls/ca/nodes-ca.key" "$@"
}

expect_fail "node no host" "--host is required" node --port=7443 --domain=rr.test
expect_fail "node no port" "--port is required" node --host=db1 --domain=rr.test
expect_fail "node no domain" "--domain is required" node --host=db1 --port=7443
expect_fail "node spiffe id" "--spiffe-id is for client" node --host=db1 --port=7443 \
	--domain=rr.test --spiffe-id=spiffe://rr.test/node/db1:7443
expect_fail "client takes no host" "belong to the command node" run --spiffe-id="$ID" --host=db1
expect_fail "node port zero" "1 to 65535" node --host=db1 --port=0 --domain=rr.test
expect_fail "node port large" "1 to 65535" node --host=db1 --port=65536 --domain=rr.test
expect_fail "node port leading zero" "1 to 65535" node --host=db1 --port=07443 --domain=rr.test
expect_fail "node port text" "1 to 65535" node --host=db1 --port=74x3 --domain=rr.test
expect_fail "node host chars" "not allowed" node --host="db 1" --port=7443 --domain=rr.test
expect_fail "node host slash" "not allowed" node --host=db1/x --port=7443 --domain=rr.test
expect_fail "node host any" "0.0.0.0" node --host=0.0.0.0 --port=7443 --domain=rr.test
expect_fail "node host v6 any" "not a node address" node --host=:: --port=7443 --domain=rr.test
expect_fail "node host v6 chars" "not an IPv6" node --host=1::g --port=7443 --domain=rr.test
# A host is at most 253 bytes, the DNS limit. A name is at most 64 bytes, the X.509 limit of a CN.
long_host() {
	printf 'a%.0s' $(seq 1 "$1")
}

expect_fail "node host long" "253 bytes" node --host="$(long_host 254)" --port=7443 \
	--domain=rr.test
expect_fail "name long" "64 bytes" run --spiffe-id="$ID" --name="$(long_host 65)"
expect_fail "node domain chars" "--domain" node --host=db1 --port=7443 --domain="rr/test"

# The default mode prints the command with the same arguments and writes nothing.
expect_ok "node default mode" node --host=db1 --port=7443 --domain=rr.test --out-dir="$WORK/nout"
grep -q "node --host=db1 --port=7443 --domain=rr.test --csr" "$WORK/out.log" \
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

expect_ok "node generate" node --host=db1.internal --port=7443 --domain=rr.test --generate-key \
	--out-dir="$WORK/nout"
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
expect_ok "node csr" node --host=db2 --port=7444 --domain=rr.test --csr="$WORK/svc.csr" \
	--out-dir="$WORK/nout"
check_node_cert "$WORK/nout/node-db2-7444.crt" "spiffe://rr.test/node/db2:7444"
openssl x509 -in "$WORK/nout/node-db2-7444.crt" -noout -text | grep -q "evil.test" \
	&& fail "the name of the request leaked into the node certificate"
expect_fail "node existing file" "exists" node --host=db2 --port=7444 --domain=rr.test \
	--csr="$WORK/svc.csr" --out-dir="$WORK/nout"
expect_ok "node force" node --host=db2 --port=7444 --domain=rr.test --csr="$WORK/svc.csr" \
	--out-dir="$WORK/nout" --force

# An IPv6 host is put in brackets in the name.
expect_ok "node v6" node --host=::1 --port=7445 --domain=rr.test --generate-key --out-dir="$WORK/nout"
check_node_cert "$WORK/nout/node---1-7445.crt" "spiffe://rr.test/node/[::1]:7445"

# node-HOST-PORT is kept up to 64 bytes. A longer one becomes node-HASH-PORT.
H54=$(long_host 54)
expect_ok "node name 64 bytes" node --host="$H54" --port=7443 --domain=rr.test --generate-key \
	--out-dir="$WORK/nlong"
check_node_cert "$WORK/nlong/node-$H54-7443.crt" "spiffe://rr.test/node/$H54:7443"

hashed_name() {
	echo "node-$(printf '%s' "$1:$2" | openssl dgst -sha256 -r | cut -c1-16)-$2"
}

H55=$(long_host 55)
N55=$(hashed_name "$H55" 7443)
expect_ok "node name 65 bytes" node --host="$H55" --port=7443 --domain=rr.test --generate-key \
	--out-dir="$WORK/nlong"
check_node_cert "$WORK/nlong/$N55.crt" "spiffe://rr.test/node/$H55:7443"

H253=$(long_host 253)
N253=$(hashed_name "$H253" 65535)
expect_ok "node host 253 default mode" node --host="$H253" --port=65535 --domain=rr.test
grep -q -- "-keyout $N253.key -out $N253.csr -subj \"/CN=$N253\"" "$WORK/out.log" \
	|| fail "node default mode does not print the hashed name"
expect_ok "node host 253" node --host="$H253" --port=65535 --domain=rr.test --generate-key \
	--out-dir="$WORK/nlong"
check_node_cert "$WORK/nlong/$N253.crt" "spiffe://rr.test/node/$H253:65535"
openssl x509 -in "$WORK/nlong/$N253.crt" -noout -subject | grep -q "CN *= *$N253$" \
	|| fail "the CN of the long host certificate is not $N253"

# The CA key must be private.
chmod 644 "$ETC/tls/ca/nodes-ca.key"
expect_fail "node open CA key" "must not be readable" node --host=db3 --port=7446 --domain=rr.test \
	--generate-key --out-dir="$WORK/nout2"
chmod 600 "$ETC/tls/ca/nodes-ca.key"

# The command line rules: --name=value or --name value, -h and -v, exit 2 for a wrong command line.
expect_exit "short version" 0 "rr_certgen " "$CERTGEN" -v
expect_exit "long version" 0 "rr_certgen " "$CERTGEN" --version
expect_exit "short help" 0 "Usage:" "$CERTGEN" -h
expect_exit "space form" 0 "makes its own key" run --spiffe-id "$ID"
expect_exit "an option for a value" 2 "write --spiffe-id=VALUE" run --spiffe-id --days=1
expect_exit "node option for a value" 2 "write --host=VALUE" node --host --port=7443 --domain=rr.test
expect_exit "ambiguous prefix" 2 "ambiguous" run --spiffe-id="$ID" --ca=x
expect_exit "flag with a value" 2 "takes no value" run --spiffe-id="$ID" --force=yes
expect_exit "operand" 2 "no operands" run --spiffe-id="$ID" extra
expect_exit "operand after --" 2 "no operands" run --spiffe-id="$ID" -- extra
expect_exit "unknown option exit" 2 "unknown option" run --spiffe-id="$ID" --bogus=1
expect_exit "missing id exit" 2 "required" run
expect_exit "bad value exit" 2 "--days" run --spiffe-id="$ID" --days=x
expect_exit "existing file exit" 1 "exists" run --spiffe-id="$ID" --csr="$WORK/svc.csr" \
	--out-dir="$WORK/out"

# The default validity is 365 days.
expect_ok "default days" run --spiffe-id=spiffe://rr.test/a/year --generate-key \
	--out-dir="$WORK/year"
openssl x509 -in "$WORK/year/year.crt" -noout -checkend $((364 * 86400)) > /dev/null 2>&1 \
	|| fail "the default validity is shorter than 365 days"
openssl x509 -in "$WORK/year/year.crt" -noout -checkend $((366 * 86400)) > /dev/null 2>&1 \
	&& fail "the default validity is longer than 365 days"

# Every client certificate comes with a profile.conf; paths in it are relative to its folder.
[ "$(cat "$WORK/year/profile.conf" | grep -v '^#')" = "$(printf 'cert = year.crt\nkey = year.key\nca = server-ca.crt')" ] \
	|| fail "out-dir profile.conf: $(cat "$WORK/year/profile.conf")"
grep -q "copy the folder" "$WORK/out.log" || fail "no hint to copy the folder"
grep -q "names no node" "$WORK/out.log" || fail "no hint that the profile names no node"
grep -q -- "rr_acl create-principal --grant=TOPIC:ACTIONS spiffe://rr.test/a/year" "$WORK/out.log" \
	|| fail "no rr_acl command"
grep -q "admin_principal = spiffe://rr.test/a/year" "$WORK/out.log" || fail "no admin_principal line"
expect_ok "csr profile" run --spiffe-id="$ID" --csr="$WORK/svc.csr" --out-dir="$WORK/csrprof"
grep -q "^key = api.key$" "$WORK/csrprof/profile.conf" || fail "csr profile has no key line"
grep -q "expects the key" "$WORK/out.log" || fail "csr mode does not say where the key goes"
[ ! -e "$WORK/nout/profile.conf" ] || fail "node mode wrote a profile"

# --profile puts the bundle in the profile folder of this user.
XDG=$WORK/xdg
P=$XDG/ratchet/profiles/me
expect_ok "profile" env XDG_CONFIG_HOME="$XDG" "$CERTGEN" --ca-cert="$ETC/tls/clients-ca.crt" \
	--ca-key="$ETC/tls/ca/clients-ca.key" --server-ca="$ETC/tls/nodes-ca.crt" \
	--config="$ETC/rr.conf" --spiffe-id="$ID" --generate-key --profile=me --node=127.0.0.1:9
[ -f "$P/api.crt" ] && [ -f "$P/api.key" ] && [ -f "$P/server-ca.crt" ] || fail "profile files"
[ "$(grep -v '^#' "$P/profile.conf")" = \
	"$(printf 'cert = api.crt\nkey = api.key\nca = server-ca.crt\nhost = 127.0.0.1\nport = 9')" ] \
	|| fail "profile.conf: $(cat "$P/profile.conf")"
MODE=$(stat -c %a "$P" 2> /dev/null || stat -f %Lp "$P")
[ "$MODE" = 700 ] || fail "profile folder mode is $MODE"
grep -q "now on this host" "$WORK/out.log" && fail "a profile of this user warns about the key"
grep -q -- "--profile=me" "$WORK/out.log" || fail "no hint to use --profile=me"
expect_exit "profile exists" 1 "exists" env XDG_CONFIG_HOME="$XDG" "$CERTGEN" \
	--ca-cert="$ETC/tls/clients-ca.crt" --ca-key="$ETC/tls/ca/clients-ca.key" \
	--server-ca="$ETC/tls/nodes-ca.crt" --config="$ETC/rr.conf" --spiffe-id="$ID" --generate-key \
	--profile=me

mkdir -p "$WORK/only"
echo "host = keep" > "$WORK/only/profile.conf"
expect_exit "profile.conf exists" 1 "profile.conf exists" run --spiffe-id="$ID" \
	--csr="$WORK/svc.csr" --out-dir="$WORK/only"
[ "$(cat "$WORK/only/profile.conf")" = "host = keep" ] || fail "profile.conf was replaced"

# A client tool reads the bundle: it gets past the files and fails only on the closed port.
expect_exit "tool reads profile" 3 "cannot connect to 127.0.0.1:9: connection failed" \
	env XDG_CONFIG_HOME="$XDG" RR_PROFILE= "$TOPIC" list-topics --profile=me --timeout=2
expect_exit "tool reads RR_PROFILE" 3 "cannot connect to 127.0.0.1:9: connection failed" \
	env XDG_CONFIG_HOME="$XDG" RR_PROFILE=me "$TOPIC" list-topics --timeout=2
grep -q "hint: is a node listening on 127.0.0.1:9" "$WORK/out.log" || fail "no hint on a failed connect"
grep -q "enddate -in $P/api.crt" "$WORK/out.log" || fail "the hint does not name the certificate"

# Without XDG_CONFIG_HOME, or with a relative one, the folder is under HOME.
expect_ok "profile in home" env XDG_CONFIG_HOME=relative HOME="$WORK/home" "$CERTGEN" \
	--ca-cert="$ETC/tls/clients-ca.crt" --ca-key="$ETC/tls/ca/clients-ca.key" \
	--server-ca="$ETC/tls/nodes-ca.crt" --config="$ETC/rr.conf" --spiffe-id="$ID" \
	--generate-key --profile=me2 "--node=[::1]:7443"
grep -q "^host = ::1$" "$WORK/home/.config/ratchet/profiles/me2/profile.conf" \
	|| fail "no IPv6 host in the home profile"

# The default mode keeps --profile and --node in the command it prints.
expect_ok "profile default mode" env XDG_CONFIG_HOME="$XDG" "$CERTGEN" --spiffe-id="$ID" \
	--profile=me3 --node=db1:7443
grep -q -- "--spiffe-id=$ID --profile=me3 --node=db1:7443 --csr=api.csr" "$WORK/out.log" \
	|| fail "the default mode drops --profile or --node"

expect_exit "profile and out-dir" 2 "not both" run --spiffe-id="$ID" --profile=a --out-dir=x
for bad in "../x" ".x" "-x" "" "a/b" "$(long_host 65)"; do
	expect_exit "profile name '$bad'" 2 "--profile must be" run --spiffe-id="$ID" --profile="$bad"
done

for bad in db1 db1: db1:0 db1:65536 db1:07443 db1:7x ::1:7443 "[::1]" "[db1]:7443" "db 1:7443" \
	":7443"; do
	expect_exit "node '$bad'" 2 "--node" run --spiffe-id="$ID" --node="$bad"
done

expect_exit "node host long" 2 "253 bytes" run --spiffe-id="$ID" --node="$(long_host 254):7443"
expect_ok "node host 253" run --spiffe-id="$ID" --node="$(long_host 253):7443"
expect_exit "node command no profile" 2 "client certificates" node --host=db1 --port=7443 \
	--domain=rr.test --profile=a
expect_exit "node command no node" 2 "client certificates" node --host=db1 --port=7443 \
	--domain=rr.test --node=db1:7443

# intermediate: a CA under the client CA for a service that issues client certificates.
irun() {
	"$CERTGEN" intermediate --ca-cert="$ETC/tls/clients-ca.crt" \
		--ca-key="$ETC/tls/ca/clients-ca.key" --config="$ETC/rr.conf" "$@"
}

I=$WORK/int
mkdir -p "$I"
openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout "$I/ui.key" \
	-out "$I/ui.csr" -subj "/CN=from the request" 2> /dev/null
chmod 600 "$I/ui.key"
expect_ok "help names intermediate" "$CERTGEN" --help
grep -q "Command intermediate" "$WORK/out.log" || fail "the help has no intermediate section"
grep -q "refuses a client CA with pathlen:0" "$WORK/out.log" || fail "the help has no pathlen rule"
expect_ok "intermediate" irun --csr="$I/ui.csr" --name=ui-int --domain=rr.test --days=20 \
	--out-dir="$I"
grep -q "admin IDs included" "$WORK/out.log" || fail "intermediate: no warning on what it can sign"
grep -q "no revocation" "$WORK/out.log" || fail "intermediate: no warning on revocation"
grep -q "chain: *$I/ui-int-chain.pem" "$WORK/out.log" || fail "intermediate: no chain path"
grep -q "BEGIN" "$WORK/out.log" && fail "intermediate: PEM on the output"
TEXT=$(openssl x509 -in "$I/ui-int.crt" -noout -text)
for want in "CA:TRUE, pathlen:0" "Certificate Sign, CRL Sign" "TLS Web Client Authentication" \
	"Subject Key Identifier" "Authority Key Identifier" "URI:rr.test"; do
	printf '%s' "$TEXT" | grep -q "$want" || fail "intermediate: no '$want'"
done
[ "$(openssl x509 -in "$I/ui-int.crt" -noout -subject)" = "subject=CN=ui-int" ] \
	|| fail "intermediate: the subject is not --name"
openssl x509 -in "$I/ui-int.crt" -noout -checkend $((21 * 86400)) > /dev/null 2>&1 \
	&& fail "intermediate: longer than --days"
[ "$(grep -c BEGIN "$I/ui-int-chain.pem")" = 2 ] || fail "intermediate: the chain is not two certificates"
[ "$(openssl x509 -in "$I/ui-int-chain.pem" -noout -fingerprint)" = \
	"$(openssl x509 -in "$I/ui-int.crt" -noout -fingerprint)" ] \
	|| fail "intermediate: the chain does not start with the intermediate"
[ "$(sed -n '/END CERTIFICATE/,$p' "$I/ui-int-chain.pem" | sed 1d)" = \
	"$(cat "$ETC/tls/clients-ca.crt")" ] || fail "intermediate: the chain does not end with the CA"
MODE=$(stat -c %a "$I/ui-int-chain.pem" 2> /dev/null || stat -f %Lp "$I/ui-int-chain.pem")
[ "$MODE" = 644 ] || fail "intermediate: chain mode is $MODE"

# Leaves signed by it chain to the client CA, inside its trust domain only.
cp "$I/ui.key" "$I/int.key"
expect_ok "leaf under intermediate" run --spiffe-id=spiffe://rr.test/ui/alice --generate-key \
	--ca-cert="$I/ui-int.crt" --ca-key="$I/int.key" --out-dir="$I/alice" --days=1
expect_ok "leaf verifies" openssl verify -purpose sslclient -CAfile "$ETC/tls/clients-ca.crt" \
	-untrusted "$I/ui-int.crt" "$I/alice/alice.crt"
expect_ok "leaf of another domain" run --spiffe-id=spiffe://other.test/ui/eve --generate-key \
	--ca-cert="$I/ui-int.crt" --ca-key="$I/int.key" --out-dir="$I/eve" --days=1
expect_fail "constraint holds" "fail" openssl verify -purpose sslclient \
	-CAfile "$ETC/tls/clients-ca.crt" -untrusted "$I/ui-int.crt" "$I/eve/eve.crt"

expect_ok "intermediate without domain" irun --csr="$I/ui.csr" --name=open --days=20 --out-dir="$I"
openssl x509 -in "$I/open.crt" -noout -text | grep -q "Name Constraints" \
	&& fail "intermediate: a constraint without --domain"
grep -q "none: client IDs in any trust domain" "$WORK/out.log" || fail "intermediate: no 'none'"

expect_exit "intermediate exists" 1 "exists" irun --csr="$I/ui.csr" --name=ui-int --days=20 \
	--out-dir="$I"
expect_ok "intermediate force" irun --csr="$I/ui.csr" --name=ui-int --days=20 --out-dir="$I" --force
expect_exit "intermediate days past the CA" 1 "at most 29 days" irun --csr="$I/ui.csr" --name=late \
	--days=31 --out-dir="$I"
[ ! -e "$I/late.crt" ] || fail "intermediate: a certificate past the CA was written"
expect_exit "intermediate no csr" 2 "--csr is required" irun --name=a
expect_exit "intermediate no name" 2 "--name is required" irun --csr="$I/ui.csr"
expect_exit "intermediate generate-key" 2 "--generate-key is refused" irun --csr="$I/ui.csr" \
	--name=a --generate-key
expect_exit "intermediate spiffe-id" 2 "--spiffe-id" irun --csr="$I/ui.csr" --name=a \
	--spiffe-id="$ID"
for opt in --profile=a --node=db1:7443 --server-ca="$ETC/tls/nodes-ca.crt"; do
	expect_exit "intermediate $opt" 2 "for client certificates" irun --csr="$I/ui.csr" --name=a "$opt"
done
expect_exit "intermediate host" 2 "command node" irun --csr="$I/ui.csr" --name=a --host=db1
expect_exit "intermediate domain" 2 "not allowed" irun --csr="$I/ui.csr" --name=a --domain="a b"
printf '[server]\npeer_tls_ca =\n' > "$I/shared.conf"
expect_exit "intermediate shared CA" 1 "set peer_tls_ca first" "$CERTGEN" intermediate \
	--ca-cert="$ETC/tls/clients-ca.crt" --ca-key="$ETC/tls/ca/clients-ca.key" \
	--config="$I/shared.conf" --csr="$I/ui.csr" --name=shared --out-dir="$I"
[ ! -e "$I/shared.crt" ] || fail "intermediate: signed with peer_tls_ca empty"
printf '[server]\nlisten_port = 7443\n' > "$I/nokey.conf"
expect_exit "intermediate no peer_tls_ca key" 1 "set peer_tls_ca first" "$CERTGEN" intermediate \
	--ca-cert="$ETC/tls/clients-ca.crt" --ca-key="$ETC/tls/ca/clients-ca.key" \
	--config="$I/nokey.conf" --csr="$I/ui.csr" --name=nokey --out-dir="$I"
expect_exit "intermediate missing config" 1 "config file is not found" "$CERTGEN" intermediate \
	--ca-cert="$ETC/tls/clients-ca.crt" --ca-key="$ETC/tls/ca/clients-ca.key" \
	--config="$I/absent.conf" --csr="$I/ui.csr" --name=absent --out-dir="$I"
[ ! -e "$I/nokey.crt" ] && [ ! -e "$I/absent.crt" ] || fail "intermediate: signed without a check"

# A client CA with pathlen:0 allows no intermediate below it; pathlen:10 does.
for n in 0 10; do
	openssl req -x509 -config "$WORK/ca.cnf" -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
		-subj "/CN=len$n ca" -keyout "$I/len$n.key" -out "$I/len$n.crt" -days 30 \
		-addext "basicConstraints=critical,CA:TRUE,pathlen:$n" \
		-addext "keyUsage=critical,keyCertSign" 2> /dev/null
	one_basic_constraints "$I/len$n.crt"
	chmod 600 "$I/len$n.key"
done
expect_exit "intermediate pathlen:0 CA" 1 \
	"this CA allows no intermediate below it (pathlen:0): make a client CA without pathlen" \
	"$CERTGEN" intermediate --ca-cert="$I/len0.crt" --ca-key="$I/len0.key" \
	--config="$ETC/rr.conf" --csr="$I/ui.csr" --name=len0int --days=20 --out-dir="$I"
grep -q -- "--ca-cert = $I/len0.crt" "$WORK/out.log" || fail "pathlen:0: the CA is not named"
[ ! -e "$I/len0int.crt" ] || fail "intermediate: signed under a pathlen:0 CA"
expect_ok "intermediate pathlen:10 CA" "$CERTGEN" intermediate --ca-cert="$I/len10.crt" \
	--ca-key="$I/len10.key" --config="$ETC/rr.conf" --csr="$I/ui.csr" --name=len10int --days=20 \
	--out-dir="$I"
expect_ok "client under a pathlen:0 CA" "$CERTGEN" --ca-cert="$I/len0.crt" --ca-key="$I/len0.key" \
	--server-ca="$ETC/tls/nodes-ca.crt" --config="$ETC/rr.conf" --spiffe-id="$ID" \
	--csr="$WORK/svc.csr" --out-dir="$I/len0cl"
expect_exit "client missing config" 0 "peer_tls_ca was not checked" "$CERTGEN" \
	--ca-cert="$ETC/tls/clients-ca.crt" --ca-key="$ETC/tls/ca/clients-ca.key" \
	--server-ca="$ETC/tls/nodes-ca.crt" --config="$I/absent.conf" --spiffe-id="$ID" \
	--csr="$WORK/svc.csr" --out-dir="$I/cl"

# With no --config the install's rr.conf is read, never rr.conf.example.
SYS=$I/sysconf
mkdir -p "$SYS"
sed "s|^SYSCONF_DIR=.*|SYSCONF_DIR='$SYS'|" "$CERTGEN" > "$I/certgen_sys"
chmod +x "$I/certgen_sys"
srun() {
	"$I/certgen_sys" intermediate --ca-cert="$ETC/tls/clients-ca.crt" \
		--ca-key="$ETC/tls/ca/clients-ca.key" --csr="$I/ui.csr" --out-dir="$I" --days=20 "$@"
}
expect_exit "intermediate no rr.conf" 1 "no rr.conf in $SYS" srun --name=none1
cp "$ETC/rr.conf" "$SYS/rr.conf.example"
expect_exit "intermediate example only" 1 "no rr.conf in $SYS" srun --name=none2
cp "$ETC/rr.conf" "$SYS/rr.conf"
expect_ok "intermediate install rr.conf" srun --name=sys
grep -q "peer_tls_ca: set in $SYS/rr.conf" "$WORK/out.log" || fail "intermediate: no config named"
[ ! -e "$I/none1.crt" ] && [ ! -e "$I/none2.crt" ] && [ -e "$I/sys.crt" ] \
	|| fail "intermediate: wrong files after the default config search"

if [ "$FAILS" -ne 0 ]; then
	echo "rr_certgen: $FAILS check(s) failed" >&2
	exit 1
fi

echo "rr_certgen: all tests passed"
