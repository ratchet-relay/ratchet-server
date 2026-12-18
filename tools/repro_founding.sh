#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Found a cluster of three real rrd processes again and again, and stop at the first founding
# whose default group gets no leader in time. The logs of that run are kept.
set -u

VERSION=1

usage() {
	cat <<'EOF'
Usage: repro_founding.sh [options]

Found a cluster of three rrd processes on 127.0.0.1, then wait until list-groups shows a
leader of the default group. Wipe the nodes and do it again. Stop at the first run whose
default group has no leader within --wait seconds: its logs stay in WORK/failed-RUN.
A run where a node lost contact with the default group keeps its logs in WORK/fenced-RUN.
Needs openssl and a built tree (rrd, rr_certgen, rr_cluster).

  -h, --help         show this help
  -v, --version      show the version
  --build=DIR        the build folder (default: build)
  --work=DIR         where the certificates and nodes go (default: a new temporary folder)
  -p, --port=PORT    client port of the first node; the others take the next two
                     (default 17443)
  --runs=N           foundings to try (default 20)
  --wait=SECONDS     how long a run waits for the leader of default (default 20)
  --load=N           also run N busy loops, to found under CPU load (default 0)

The exit code is 0 when every run got its leaders, 1 when one did not, 2 for a usage error
and 3 when the cluster could not be started or founded.
EOF
}

BUILD=build
WORK=
PORT=17443
RUNS=20
WAIT=20
LOAD=0

while [ $# -gt 0 ]; do
	case "$1" in
		-h | --help)
			usage
			exit 0
			;;
		-v | --version)
			echo "repro_founding.sh $VERSION"
			exit 0
			;;
		--build=*) BUILD=${1#*=} ;;
		--work=*) WORK=${1#*=} ;;
		--port=*) PORT=${1#*=} ;;
		-p)
			[ $# -ge 2 ] || { usage >&2; exit 2; }
			PORT=$2
			shift
			;;
		-p*) PORT=${1#-p} ;;
		--runs=*) RUNS=${1#*=} ;;
		--wait=*) WAIT=${1#*=} ;;
		--load=*) LOAD=${1#*=} ;;
		--) shift; break ;;
		*)
			echo "repro_founding.sh: unknown option '$1'" >&2
			usage >&2
			exit 2
			;;
	esac
	shift
done

for v in "$PORT" "$RUNS" "$WAIT" "$LOAD"; do
	case "$v" in
		'' | *[!0-9]*)
			echo "repro_founding.sh: '$v' is not a number" >&2
			exit 2
			;;
	esac
done

RRD=$BUILD/rrd
CERTGEN=$BUILD/tools/rr_certgen
CLUSTER=$BUILD/src/cli/rr_cluster

for b in "$RRD" "$CERTGEN" "$CLUSTER"; do
	[ -x "$b" ] || { echo "repro_founding.sh: $b is not built (--build=$BUILD)" >&2; exit 3; }
done

[ -n "$WORK" ] || WORK=$(mktemp -d "${TMPDIR:-/tmp}/repro-founding.XXXXXX")
mkdir -p "$WORK/ca" "$WORK/tls" "$WORK/client" || exit 3
WORK=$(cd "$WORK" && pwd)
CLIENT_ID=spiffe://example.org/repro/admin
PIDS=()
LOAD_PIDS=()

stop_nodes() {
	for pid in "${PIDS[@]+"${PIDS[@]}"}"; do
		kill "$pid" 2> /dev/null
	done

	for pid in "${PIDS[@]+"${PIDS[@]}"}"; do
		wait "$pid" 2> /dev/null
	done

	PIDS=()
}

finish() {
	stop_nodes

	for pid in "${LOAD_PIDS[@]+"${LOAD_PIDS[@]}"}"; do
		kill "$pid" 2> /dev/null
	done
}

trap finish EXIT
trap 'exit 3' INT TERM

now_ms() {
	perl -MTime::HiRes=time -e 'printf "%d\n", time * 1000'
}

run_quiet() {
	"$@" > "$WORK/cmd.out" 2>&1 || { echo "failed: $*" >&2; cat "$WORK/cmd.out" >&2; exit 3; }
}

make_ca() {
	# Our own config: OpenSSL 1.1.1 would add its default v3_ca Basic Constraints to ours.
	printf '%s\n' '[req]' 'distinguished_name = dn' 'x509_extensions = ca_ext' '[dn]' '[ca_ext]' \
		'subjectKeyIdentifier = hash' 'authorityKeyIdentifier = keyid:always' > "$WORK/ca.cnf"
	run_quiet openssl req -x509 -config "$WORK/ca.cnf" -newkey ec \
		-pkeyopt ec_paramgen_curve:P-256 -nodes \
		-keyout "$WORK/ca/$1.key" -out "$WORK/tls/$1.pem" -subj "/CN=$1" -days 2 \
		-addext basicConstraints=critical,CA:TRUE,pathlen:0 \
		-addext keyUsage=critical,keyCertSign,cRLSign
	chmod 600 "$WORK/ca/$1.key"
}

make_ca nodes-ca
make_ca clients-ca
run_quiet "$CERTGEN" --spiffe-id="$CLIENT_ID" --generate-key --name=admin \
	--out-dir="$WORK/client" --days=1 --ca-cert="$WORK/tls/clients-ca.pem" \
	--ca-key="$WORK/ca/clients-ca.key" --server-ca="$WORK/tls/nodes-ca.pem" --force

NODES=()

for i in 0 1 2; do
	port=$((PORT + i))
	dir=$WORK/node$i
	NODES+=("--node=127.0.0.1:$port")
	mkdir -p "$dir/tls" || exit 3
	run_quiet "$CERTGEN" node --host=127.0.0.1 --port="$port" --domain=example.org \
		--generate-key --name=node --out-dir="$dir/tls" --days=1 \
		--ca-cert="$WORK/tls/nodes-ca.pem" --ca-key="$WORK/ca/nodes-ca.key"
	cat > "$dir/rr.conf" << EOF
[server]
server_role = clustered
listen_addr = 127.0.0.1
listen_port = $port
tls_cert = $dir/tls/node.crt
tls_key = $dir/tls/node.key
tls_ca = $WORK/tls/clients-ca.pem
peer_tls_ca = $WORK/tls/nodes-ca.pem
pid_file =


[security]
file_encryption_enabled = false
kek_path =
admin_principal = $CLIENT_ID


[resources]
network_threads = 1
writer_threads = 1
pin_threads = false


[extensions]
extension_path = extensions


[logging]
level = info
format = text
file = rrd.log
EOF
done

# client COMMAND [options]: rr_cluster with the admin certificate.
client() {
	local cmd=$1
	shift
	"$CLUSTER" "$cmd" --cert="$WORK/client/admin.crt" --key="$WORK/client/admin.key" \
		--ca="$WORK/tls/nodes-ca.pem" --timeout=5 "$@"
}

# HOST:PORT of the leader of the default group, as the first node lists it, or nothing.
default_leader() {
	client list-groups --host=127.0.0.1 --port="$PORT" 2> /dev/null |
		awk '$1 == "group" && $2 == "default:" && $3 == "leader" && $4 ~ /:[0-9]+,$/ {
			sub(/,$/, "", $4)
			print $4
			exit
		}'
}

start_nodes() {
	for i in 0 1 2; do
		dir=$WORK/node$i
		rm -rf "$dir/data"
		mkdir -p "$dir/data/extensions"
		"$RRD" --config "$dir/rr.conf" -D "$dir/data" > "$dir/rrd.out" 2>&1 &
		PIDS+=($!)
	done

	local end=$(($(now_ms) + 20000))

	for i in 0 1 2; do
		until grep -q "rrd ready" "$WORK/node$i/data/rrd.log" 2> /dev/null; do
			if [ "$(now_ms)" -gt "$end" ]; then
				echo "node $i did not start:" >&2
				cat "$WORK/node$i/rrd.out" "$WORK/node$i/data/rrd.log" >&2 2> /dev/null
				exit 3
			fi

			sleep 0.05
		done
	done
}

for _ in $(seq 1 "$LOAD"); do
	(while :; do :; done) &
	LOAD_PIDS+=($!)
done

fails=0

for run in $(seq 1 "$RUNS"); do
	start_nodes
	t0=$(now_ms)

	if ! client start-cluster "${NODES[@]}" --healthy-wait=60 > "$WORK/found.out" 2>&1; then
		echo "run $run: start-cluster failed:" >&2
		cat "$WORK/found.out" >&2
		exit 3
	fi

	t1=$(now_ms)
	leader=
	end=$((t1 + WAIT * 1000))

	while [ -z "$leader" ] && [ "$(now_ms)" -lt "$end" ]; do
		leader=$(default_leader)
		[ -n "$leader" ] || sleep 0.05
	done

	t2=$(now_ms)
	refused=$(cat "$WORK"/node?/data/rrd.log | grep -c "has no state but is a voting member")
	fenced=$(cat "$WORK"/node?/data/rrd.log | grep -c "no contact with group default")

	if [ -z "$leader" ]; then
		echo "run $run: FAILED, no leader of default after ${WAIT} s" \
			"(found $((t1 - t0)) ms, fresh refusals $refused, fenced $fenced)"
		mkdir -p "$WORK/failed-$run"

		for i in 0 1 2; do
			cp "$WORK/node$i/data/rrd.log" "$WORK/failed-$run/node$i.log"
		done

		client list-groups --host=127.0.0.1 --port="$PORT" > "$WORK/failed-$run/groups.txt" 2>&1
		echo "logs: $WORK/failed-$run"
		fails=1
		break
	fi

	if [ "$fenced" -gt 0 ]; then
		mkdir -p "$WORK/fenced-$run"

		for i in 0 1 2; do
			cp "$WORK/node$i/data/rrd.log" "$WORK/fenced-$run/node$i.log"
		done
	fi

	echo "run $run: ok, found $((t1 - t0)) ms, default leader $leader after $((t2 - t1)) ms" \
		"(fresh refusals $refused, fenced $fenced)"
	stop_nodes
done

exit $fails
