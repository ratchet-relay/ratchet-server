#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_image.sh <image>
# Checks a server image: it runs as UID 10001, holds no keys, carries the tools and license files,
# and with no arguments uses its built-in config and data directory and refuses to start with no
# KEK. With throwaway CAs, a node certificate and a KEK in volumes (made by the image's own user),
# and a config and data directory at other paths given as arguments, it starts, logs that it is
# ready and answers rr_health over mTLS.
set -u

IMAGE=$1
RUN_ID=rr-image-test-$$
FAILS=0
READY_WAIT_S=60

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

cleanup() {
	docker rm -f -v "$RUN_ID" > /dev/null 2>&1
	docker volume rm -f "$RUN_ID-tls" "$RUN_ID-keys" "$RUN_ID-conf" "$RUN_ID-data" > /dev/null 2>&1
	docker network rm "$RUN_ID" > /dev/null 2>&1
}

trap cleanup EXIT

# in_image <command>: runs a bash command in the image with the test volumes mounted.
in_image() {
	docker run --rm --network "$RUN_ID" --entrypoint bash \
		-v "$RUN_ID-tls:/etc/ratchet/tls" -v "$RUN_ID-keys:/etc/ratchet/keys" \
		-v "$RUN_ID-conf:/conf" "$IMAGE" -c "$1"
}

docker network create "$RUN_ID" > /dev/null || exit 1

# /conf and /data are not folders of the image, so their new volumes belong to root.
docker run --rm --user 0 --entrypoint chown -v "$RUN_ID-conf:/conf" -v "$RUN_ID-data:/data" \
	"$IMAGE" ratchet:ratchet /conf /data || exit 1

ID=$(docker run --rm --entrypoint id "$IMAGE")
[ "$ID" = "uid=10001(ratchet) gid=10001(ratchet) groups=10001(ratchet)" ] \
	|| fail "the image user is '$ID', not ratchet 10001:10001"

KEYS=$(docker run --rm --entrypoint find "$IMAGE" /etc/ratchet -type f \
	\( -name '*.key' -o -name '*.pem' -o -name '*.bin' \))
[ -z "$KEYS" ] || fail "the image holds key material: $KEYS"

LEVEL=$(docker run --rm --entrypoint sed "$IMAGE" -n 's/^level = //p' /etc/ratchet/rr.conf)
[ "$LEVEL" = info ] || fail "the built-in config logs at level '$LEVEL', not info"

for f in /usr/bin/rrd /usr/bin/rr_cluster /usr/bin/rr_health /usr/bin/rr_acl /usr/bin/rr_topic \
	/usr/bin/rr_certgen /usr/bin/openssl /usr/lib/ratchet/extensions/rr_protobuf.so \
	/usr/share/doc/ratchet/LICENSE /usr/share/doc/ratchet/NOTICE /etc/ratchet/rr.conf; do
	docker run --rm --entrypoint test "$IMAGE" -e "$f" || fail "the image has no $f"
done

OUT=$(docker run --rm "$IMAGE" 2>&1)
case $OUT in
	*"config file /etc/ratchet/rr.conf"*) ;;
	*) fail "with no arguments rrd did not read /etc/ratchet/rr.conf: $OUT" ;;
esac
case $OUT in
	*"data directory /var/lib/ratchet"*) ;;
	*) fail "with no arguments the data directory is not /var/lib/ratchet: $OUT" ;;
esac
case $OUT in
	*"the KEK file does not exist (kek_path = /etc/ratchet/keys/kek.bin)"*) ;;
	*) fail "with no KEK rrd did not stop on it: $OUT" ;;
esac

# The node name is the container name: rr_health dials it over the test network.
in_image "set -e
	cd /etc/ratchet/tls
	mkdir -p ca
	printf '%s\\n' '[req]' 'distinguished_name = dn' 'x509_extensions = ca_ext' '[dn]' '[ca_ext]' \
		'subjectKeyIdentifier = hash' 'authorityKeyIdentifier = keyid:always' > /tmp/ca.cnf
	for ca in clients-ca nodes-ca; do
		openssl req -x509 -config /tmp/ca.cnf -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
			-subj /CN=\$ca -keyout ca/\$ca.key -out \$ca.pem -days 2 \
			-addext basicConstraints=critical,CA:TRUE,pathlen:0 \
			-addext keyUsage=critical,keyCertSign,cRLSign 2> /dev/null
		n=\$(openssl x509 -in \$ca.pem -noout -text | grep -c 'X509v3 Basic Constraints')
		[ \"\$n\" = 1 ] || { echo \"\$ca has \$n Basic Constraints, not 1\" >&2; exit 1; }
	done
	rr_certgen node --host=$RUN_ID --port=7443 --domain=test.example --generate-key --days=2 \
		--name=server --out-dir=. > /dev/null 2>&1
	mv server.crt server.pem
	rr_certgen --spiffe-id=spiffe://test.example/admin --generate-key --days=2 --out-dir=/conf \
		--node=$RUN_ID:7443 > /dev/null 2>&1
	head -c 32 /dev/urandom > /etc/ratchet/keys/kek.bin
	chmod 0600 /etc/ratchet/keys/kek.bin
	sed -e 's|^admin_principal =.*|admin_principal = spiffe://test.example/admin|' \
		-e 's|^level = .*|level = info|' /etc/ratchet/rr.conf > /conf/rr.conf" \
	|| fail "could not make the test keys and config"

docker run -d --name "$RUN_ID" --network "$RUN_ID" \
	-v "$RUN_ID-tls:/etc/ratchet/tls:ro" -v "$RUN_ID-keys:/etc/ratchet/keys:ro" \
	-v "$RUN_ID-conf:/conf:ro" -v "$RUN_ID-data:/data" "$IMAGE" --config=/conf/rr.conf -D /data \
	> /dev/null \
	|| fail "could not start the server container"

READY=0

for _ in $(seq "$READY_WAIT_S"); do
	if docker logs "$RUN_ID" 2>&1 | grep -qE 'rrd\)? ready'; then
		READY=1
		break
	fi

	if [ "$(docker inspect -f '{{.State.Running}}' "$RUN_ID")" != true ]; then
		break
	fi

	sleep 1
done

LOG=$(docker logs "$RUN_ID" 2>&1)
case $LOG in
	*"config file /conf/rr.conf"*"data directory /data"*) ;;
	*) fail "the arguments did not set the config and data directory: $(echo "$LOG" | head -5)" ;;
esac

if [ "$READY" -ne 1 ]; then
	fail "rrd did not log that it is ready within $READY_WAIT_S s: $(docker logs "$RUN_ID" 2>&1 | tail -20)"
else
	HEALTH=$(in_image "rr_health --host $RUN_ID --port 7443 --cert /conf/admin.crt \
		--key /conf/admin.key --ca /etc/ratchet/tls/nodes-ca.pem" 2>&1)
	case $HEALTH in
		ok*) ;;
		*) fail "rr_health did not answer ok: $HEALTH" ;;
	esac
fi

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS check(s) failed" >&2
	exit 1
fi

echo "PASS"
