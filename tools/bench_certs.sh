#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Make the certificates of an rr_bench replicate run: two CAs, one node certificate per port and
# the admin certificate that founds the cluster.
set -u
umask 077

VERSION=1
# BENCH_ADMIN_ID in src/bench/rr_bench.h.
ADMIN_ID=spiffe://rr-bench.test/admin
DOMAIN=rr-bench.test

usage() {
	cat <<'EOF'
Usage: bench_certs.sh --dir=DIR --ports=LIST [options]

Make the certificates that rr_bench replicate --certs=DIR reads: nodes-ca.pem and clients-ca.pem
(keys in DIR/ca), node-PORT.crt and node-PORT.key for each port on 127.0.0.1, and admin.crt and
admin.key. The CAs are valid for 2 days, the certificates for 1: make them again after that. For
developers: the keys are not protected. Needs openssl and a built tree (rr_certgen).

  -h, --help         show this help
  -v, --version      show the version
  --dir=DIR          where the files go. It must be missing or empty
  --ports=LIST       the ports of the nodes, separated by commas, as rr_bench --ports
  --build=DIR        the build folder (default: build)

The exit code is 0 when every file was made, 2 for a usage error and 1 when a step failed.
EOF
}

DIR=
PORTS=
BUILD=build

while [ $# -gt 0 ]; do
	case "$1" in
		-h | --help)
			usage
			exit 0
			;;
		-v | --version)
			echo "bench_certs.sh $VERSION"
			exit 0
			;;
		--dir=*) DIR=${1#*=} ;;
		--ports=*) PORTS=${1#*=} ;;
		--build=*) BUILD=${1#*=} ;;
		--) shift; break ;;
		*)
			echo "bench_certs.sh: unknown option '$1'" >&2
			usage >&2
			exit 2
			;;
	esac
	shift
done

[ $# -eq 0 ] || { echo "bench_certs.sh: takes no operands: $1" >&2; exit 2; }
[ -n "$DIR" ] || { echo "bench_certs.sh: --dir is required" >&2; exit 2; }
[ -n "$PORTS" ] || { echo "bench_certs.sh: --ports is required" >&2; exit 2; }

IFS=, read -r -a PORT_LIST <<< "$PORTS"

for p in "${PORT_LIST[@]}"; do
	case "$p" in
		'' | *[!0-9]*)
			echo "bench_certs.sh: '$p' is not a port (--ports = $PORTS)" >&2
			exit 2
			;;
	esac

	if [ "$p" -lt 1 ] || [ "$p" -gt 65535 ]; then
		echo "bench_certs.sh: $p is not a port from 1 to 65535 (--ports = $PORTS)" >&2
		exit 2
	fi
done

CERTGEN=$BUILD/tools/rr_certgen
[ -x "$CERTGEN" ] || { echo "bench_certs.sh: $CERTGEN is not built (--build = $BUILD)" >&2; exit 1; }

if [ -e "$DIR" ] && [ -n "$(ls -A "$DIR")" ]; then
	echo "bench_certs.sh: the folder is not empty (--dir = $DIR)" >&2
	exit 1
fi

mkdir -p "$DIR/ca" || exit 1

run_quiet() {
	"$@" > "$DIR/cmd.out" 2>&1 || { echo "bench_certs.sh: failed: $*" >&2; cat "$DIR/cmd.out" >&2; exit 1; }
}

make_ca() {
	# Our own config: OpenSSL 1.1.1 would add its default v3_ca Basic Constraints to ours.
	printf '%s\n' '[req]' 'distinguished_name = dn' 'x509_extensions = ca_ext' '[dn]' '[ca_ext]' \
		'subjectKeyIdentifier = hash' 'authorityKeyIdentifier = keyid:always' > "$DIR/ca.cnf"
	run_quiet openssl req -x509 -config "$DIR/ca.cnf" -newkey ec \
		-pkeyopt ec_paramgen_curve:P-256 -nodes \
		-keyout "$DIR/ca/$1.key" -out "$DIR/$1.pem" -subj "/CN=rr_bench $1" -days 2 \
		-addext basicConstraints=critical,CA:TRUE,pathlen:0 \
		-addext keyUsage=critical,keyCertSign,cRLSign
}

make_ca nodes-ca
make_ca clients-ca
run_quiet "$CERTGEN" --spiffe-id="$ADMIN_ID" --generate-key --name=admin --out-dir="$DIR" \
	--days=1 --ca-cert="$DIR/clients-ca.pem" --ca-key="$DIR/ca/clients-ca.key" \
	--server-ca="$DIR/nodes-ca.pem" --force

for p in "${PORT_LIST[@]}"; do
	run_quiet "$CERTGEN" node --host=127.0.0.1 --port="$p" --domain="$DOMAIN" --generate-key \
		--name="node-$p" --out-dir="$DIR" --days=1 --ca-cert="$DIR/nodes-ca.pem" \
		--ca-key="$DIR/ca/nodes-ca.key"
done

rm -f "$DIR/cmd.out"
echo "bench_certs.sh: certificates for ports $PORTS in $DIR"
