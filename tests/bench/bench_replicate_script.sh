#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# tools/bench_certs.sh and rr_bench replicate together: certificates for three fixed ports, then
# 20 messages. Usage: bench_replicate_script.sh BENCH_CERTS_SH BUILD_DIR
set -u

SCRIPT=$1
BUILD=$2
WORK=bench_replicate_script.work
PORTS=31911,31912,31913

rm -rf "$WORK"

if ! bash "$SCRIPT" --dir="$WORK/certs" --ports="$PORTS" --build="$BUILD"; then
	echo "FAIL bench_certs.sh"
	exit 1
fi

out=$("$BUILD/src/bench/rr_bench" replicate --dir="$WORK/nodes" --certs="$WORK/certs" \
	--ports="$PORTS" --count=20 2>&1)
rc=$?

if [ $rc -ne 0 ] || ! printf '%s\n' "$out" | grep -q "every node applied index"; then
	printf '%s\n' "$out"
	echo "FAIL rr_bench replicate exited $rc"
	exit 1
fi

# A second run of the script into the same folder is refused before it touches the CA.
ca_before=$(cksum < "$WORK/certs/nodes-ca.pem")

if bash "$SCRIPT" --dir="$WORK/certs" --ports="$PORTS" --build="$BUILD" 2> /dev/null; then
	echo "FAIL bench_certs.sh made certificates into a folder that is not empty"
	exit 1
fi

if [ "$(cksum < "$WORK/certs/nodes-ca.pem")" != "$ca_before" ]; then
	echo "FAIL bench_certs.sh replaced the CA of a folder that is not empty"
	exit 1
fi

[ -n "${RR_TEST_KEEP:-}" ] || rm -rf "$WORK"
