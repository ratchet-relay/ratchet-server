#!/usr/bin/env bash
# Check that ThreadSanitizer finds memory-order bugs: the canary must report its race, and each
# mutant that weakens a release or an acquire of the certificate ring must make its test fail.
# Run it on Linux: TSan on macOS reports none of them.
set -u

VERSION=1

usage() {
	cat <<'EOF'
Usage: test_tsan_order.sh SOURCE_DIR TSAN_BUILD_DIR

Check that a ThreadSanitizer build reports memory-order bugs. TSAN_BUILD_DIR is configured with
-fsanitize=thread. The source file of each mutant is restored on exit.

  -h, --help     show this help
  -v, --version  show the version
EOF
}

case "${1:-}" in
	-h | --help)
		usage
		exit 0
		;;
	-v | --version)
		echo "test_tsan_order.sh $VERSION"
		exit 0
		;;
esac

if [ $# -ne 2 ]; then
	usage >&2
	exit 2
fi

SRC=$1
BUILD=$2
RING=$SRC/src/net/cert_ring.c
SAVED=$(mktemp)
LOG=$(mktemp)
FAILS=0

cp "$RING" "$SAVED" || exit 1
trap 'cp "$SAVED" "$RING"; touch "$RING"; rm -f "$SAVED" "$LOG"' EXIT

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

build() {
	cmake --build "$BUILD" --target "$@" > "$LOG" 2>&1 || { cat "$LOG" >&2; return 1; }
}

# ring_fails: test_cert_ring fails or TSan reports, in any of three runs
ring_fails() {
	for _ in 1 2 3; do
		if ! "$BUILD/tests/net/test_cert_ring" > "$LOG" 2>&1 || grep -q ThreadSanitizer "$LOG"; then
			return 0
		fi
	done

	return 1
}

build test_tsan_canary test_cert_ring || exit 1
"$BUILD/tests/platform/test_tsan_canary" > "$LOG" 2>&1

if grep -q "ThreadSanitizer: data race" "$LOG"; then
	echo "ok: the canary race is reported"
else
	fail "the canary race is not reported: this TSan does not check memory order"
fi

if ring_fails; then
	fail "test_cert_ring fails before any mutant: $(cat "$LOG")"
fi

# mutate <what> <exact text> <replacement>: one mutant of the ring, which TSan must catch
mutate() {
	local what=$1 from=$2 to=$3

	cp "$SAVED" "$RING"
	FROM=$from TO=$to perl -0pi -e 's/\Q$ENV{FROM}\E/$ENV{TO}/' "$RING"

	if cmp -s "$SAVED" "$RING"; then
		fail "$what: the text to mutate is not in cert_ring.c"
		return
	fi

	touch "$RING"

	if ! build test_cert_ring; then
		fail "$what: the mutant does not build"
	elif ring_fails; then
		echo "ok: $what is caught"
	else
		fail "$what survives"
	fi
}

mutate "writer publishes tail relaxed" \
	"tail + LEN_BYTES + len, memory_order_release" "tail + LEN_BYTES + len, memory_order_relaxed"
mutate "reader loads tail relaxed" \
	"tail = atomic_load_explicit(&r->tail, memory_order_acquire)" \
	"tail = atomic_load_explicit(&r->tail, memory_order_relaxed)"
mutate "reader publishes head relaxed" \
	"head + LEN_BYTES + n, memory_order_release" "head + LEN_BYTES + n, memory_order_relaxed"
mutate "writer loads head relaxed" \
	"head = atomic_load_explicit(&r->head, memory_order_acquire)" \
	"head = atomic_load_explicit(&r->head, memory_order_relaxed)"

cp "$SAVED" "$RING"
touch "$RING"
build test_cert_ring || fail "the restored ring does not build"

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS checks failed" >&2
	exit 1
fi

echo "test_tsan_order: all checks passed"
