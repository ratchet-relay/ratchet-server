#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Check that ThreadSanitizer finds memory-order bugs: the canary must report its race, and each
# mutant that weakens a release or an acquire of a handoff must make its test fail.
# Run it on Linux: TSan on macOS reports none of them.
set -u

VERSION=6

usage() {
	cat <<'USAGE'
Usage: test_tsan_order.sh SOURCE_DIR TSAN_BUILD_DIR

Check that a ThreadSanitizer build reports memory-order bugs. TSAN_BUILD_DIR is configured with
-fsanitize=thread. The source file of each mutant is restored on exit.

  -h, --help     show this help
  -v, --version  show the version
USAGE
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
SAVED=$(mktemp)
LOG=$(mktemp)
FAILS=0
CUR=

restore() {
	if [ -n "$CUR" ]; then
		cp "$SAVED" "$CUR"
		touch "$CUR"
		CUR=
	fi
}

trap 'restore; rm -f "$SAVED" "$LOG"' EXIT

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

build() {
	cmake --build "$BUILD" --target "$@" > "$LOG" 2>&1 || { cat "$LOG" >&2; return 1; }
}

# fails <binary>: the test fails or TSan reports, in any of three runs
fails() {
	for _ in 1 2 3; do
		if ! "$BUILD/$1" > "$LOG" 2>&1 || grep -q ThreadSanitizer "$LOG"; then
			return 0
		fi
	done

	return 1
}

# check <file> <target> <binary> then pairs of <what> <exact text> <replacement>: each pair is one
# mutant of the file, which TSan must catch in the binary
check() {
	local file=$SRC/$1 target=$2 binary=$3
	shift 3

	build "$target" || { fail "$target does not build"; return; }

	if fails "$binary"; then
		fail "$target fails before any mutant: $(cat "$LOG")"
		return
	fi

	cp "$file" "$SAVED" || exit 1
	CUR=$file

	while [ $# -ge 3 ]; do
		local what=$1
		cp "$SAVED" "$file"
		FROM=$2 TO=$3 perl -0pi -e 's/\Q$ENV{FROM}\E/$ENV{TO}/' "$file"
		shift 3

		if cmp -s "$SAVED" "$file"; then
			fail "$what: the text to mutate is not in $(basename "$file")"
			continue
		fi

		touch "$file"

		if ! build "$target"; then
			fail "$what: the mutant does not build"
		elif fails "$binary"; then
			echo "ok: $what is caught"
		else
			fail "$what survives"
		fi
	done

	restore
	build "$target" || fail "the restored $(basename "$file") does not build"
}

build test_tsan_canary || exit 1
"$BUILD/tests/platform/test_tsan_canary" > "$LOG" 2>&1

if grep -q "ThreadSanitizer: data race" "$LOG"; then
	echo "ok: the canary race is reported"
else
	fail "the canary race is not reported: this TSan does not check memory order"
fi

check src/core/pool.c test_pool tests/core/test_pool \
	"remote put publishes relaxed" \
	"memory_order_release, memory_order_relaxed));" \
	"memory_order_relaxed, memory_order_relaxed));" \
	"owner takes the remote list relaxed" \
	"remote_head, NULL, memory_order_acquire" "remote_head, NULL, memory_order_relaxed"

check src/core/log.c test_log_sink tests/core/test_log_sink \
	"a logging thread leaves its sink relaxed" \
	"g_sink_users[epoch & 1u], 1u, memory_order_release" \
	"g_sink_users[epoch & 1u], 1u, memory_order_relaxed"

check src/server/server_member.c test_server_probe tests/server/test_server_probe \
	"probe answer published relaxed" \
	"test_probe_seq, 1u, memory_order_release" "test_probe_seq, 1u, memory_order_relaxed" \
	"probe wait reads the answer relaxed" \
	"while (atomic_load_explicit(&srv->test_probe_seq, memory_order_acquire) == seq)" \
	"while (atomic_load_explicit(&srv->test_probe_seq, memory_order_relaxed) == seq)"

check src/txn/apply_writer.c test_apply_writers tests/txn/test_apply_writers \
	"a run is handed to its writer relaxed" \
	"atomic_store_explicit(&w->run_head, w->run_next, memory_order_release);" \
	"atomic_store_explicit(&w->run_head, w->run_next, memory_order_relaxed);" \
	"a writer publishes its report relaxed" \
	"atomic_store_explicit(&w->run_done, n + 1u, memory_order_release);" \
	"atomic_store_explicit(&w->run_done, n + 1u, memory_order_relaxed);" \
	"the apply takes the reports relaxed" \
	"uint64_t done = atomic_load_explicit(&w->run_done, memory_order_acquire);
	rr_status_t first" \
	"uint64_t done = atomic_load_explicit(&w->run_done, memory_order_relaxed);
	rr_status_t first"

check src/txn/apply_store_queue.c test_apply_store tests/txn/test_apply_store \
	"an entry is handed to the store relaxed" \
	"atomic_store_explicit(&s->decided, e->index, memory_order_release);" \
	"atomic_store_explicit(&s->decided, e->index, memory_order_relaxed);" \
	"the push reads the stored index relaxed" \
	"return atomic_load_explicit(&s->stored, memory_order_acquire);" \
	"return atomic_load_explicit(&s->stored, memory_order_relaxed);" \
	"a directive is linked relaxed" \
	"atomic_store_explicit(&s->dir_tail->next, d, memory_order_release);" \
	"atomic_store_explicit(&s->dir_tail->next, d, memory_order_relaxed);"

check src/txn/apply_store_thread.c test_apply_store tests/txn/test_apply_store \
	"the store publishes the stored index relaxed" \
	"atomic_store_explicit(&s->stored, te->index, memory_order_release);" \
	"atomic_store_explicit(&s->stored, te->index, memory_order_relaxed);" \
	"the store reads the decided index relaxed" \
	"decided = atomic_load_explicit(&s->decided, memory_order_acquire);" \
	"decided = atomic_load_explicit(&s->decided, memory_order_relaxed);" \
	"the store publishes the written index relaxed" \
	"atomic_store_explicit(&s->written, written, memory_order_release);" \
	"atomic_store_explicit(&s->written, written, memory_order_relaxed);" \
	"the store frees a ring slot before it read the entry" \
	"	rr_txlog_entry_t te = {.index = se->index," \
	"	atomic_store_explicit(&s->stored, se->index, memory_order_release);
	rr_txlog_entry_t te = {.index = se->index,"

check src/txn/apply_store_note.c test_apply_store tests/txn/test_apply_store \
	"the store posts a note relaxed" \
	"atomic_store_explicit(&s->note_head, head + 1u, memory_order_release);" \
	"atomic_store_explicit(&s->note_head, head + 1u, memory_order_relaxed);"

if [ "$FAILS" -ne 0 ]; then
	echo "$FAILS checks failed" >&2
	exit 1
fi

echo "test_tsan_order: all checks passed"
