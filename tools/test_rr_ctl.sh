#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: test_rr_ctl.sh <rr_ctl> <fake rrd> <work dir>
set -u

CTL=$1
FAKE=$2
WORK=$3
FAILS=0

fail() {
	echo "FAIL: $*" >&2
	FAILS=$((FAILS + 1))
}

rm -rf "$WORK"
mkdir -p "$WORK"
export FAKE_RRD_DIR=$WORK
export RR_CTL_RRD=$FAKE
export FAKE_RRD_MODE=normal
export TMPDIR=$WORK
touch "$WORK/rr.conf"

PIDFILE=$WORK/rrd.pid

# ctl <args...>: run rr_ctl with the test config. The output goes to $WORK/out.log.
ctl() {
	"$CTL" --config="$WORK/rr.conf" "$@" > "$WORK/out.log" 2>&1
}

# expect <what> <exit code> <message part> <rr_ctl args...>
expect() {
	local what=$1 want=$2 part=$3 got
	shift 3
	ctl "$@"
	got=$?
	if [ "$got" -ne "$want" ]; then
		fail "$what: exit $got, wanted $want: $(cat "$WORK/out.log")"
	elif [ -n "$part" ] && ! grep -q -- "$part" "$WORK/out.log"; then
		fail "$what: no '$part' in: $(cat "$WORK/out.log")"
	fi
}

alive() {
	kill -0 "$1" 2> /dev/null
}

pid_now() {
	head -n 1 "$PIDFILE" 2> /dev/null
}

# Usage errors.
"$CTL" > /dev/null 2>&1; [ $? -eq 2 ] || fail "no command must exit 2"
"$CTL" frobnicate > /dev/null 2>&1; [ $? -eq 2 ] || fail "unknown command must exit 2"
"$CTL" --stop-timeout x status > /dev/null 2>&1; [ $? -eq 2 ] || fail "bad timeout must exit 2"
"$CTL" --help > /dev/null 2>&1 || fail "--help must exit 0"
"$CTL" --timeout=1 status > /dev/null 2>&1; [ $? -eq 2 ] || fail "--timeout is gone: must exit 2"
expect "status, after the command" 3 "not running" status --stop-timeout 5
expect "--config with a space" 3 "not running" --config "$WORK/rr.conf" status
expect "an option for a value" 2 "--config takes a value: write --config=VALUE" --config -D x status
expect "-D with no space" 3 "not running" "-D$WORK" status
expect "-v" 0 "rr_ctl " -v
expect "--version" 0 "rr_ctl " --version
expect "two commands" 2 "give one command only" status stop

# Stopped.
expect "status of a stopped server" 3 "not running" status
expect "stop of a stopped server" 0 "not running" stop
expect "check-config" 0 "config ok" check-config

# Start, status, a second start.
expect "start" 0 "started" start
pid1=$(pid_now)
if [ -z "$pid1" ] || ! alive "$pid1"; then
	fail "start left no running server"
fi
expect "status" 0 "running (pid $pid1)" status
expect "second start" 0 "already running" start
[ "$(pid_now)" = "$pid1" ] || fail "a second start changed the pid"

# Reload: a bad config changes nothing, a good one sends SIGHUP.
FAKE_RRD_MODE=badconfig expect "reload with a bad config" 1 "not valid" reload
sleep 0.3
[ ! -e "$WORK/events" ] || fail "a bad config must not send SIGHUP"
expect "reload" 0 "reload requested" reload

for _ in 1 2 3 4 5 6 7 8 9 10; do
	[ -e "$WORK/events" ] && break
	sleep 0.2
done
[ -e "$WORK/events" ] || fail "reload did not send SIGHUP"

# Restart gives a new process.
expect "restart" 0 "started" restart
pid2=$(pid_now)
[ -n "$pid2" ] && [ "$pid2" != "$pid1" ] || fail "restart kept the old process"
alive "$pid1" && fail "restart left the old process"

# Stop.
expect "stop" 0 "stopped" stop
alive "$pid2" && fail "stop left the process"
[ ! -e "$PIDFILE" ] || fail "stop left the pid file"

# A bad config stops start before anything runs.
FAKE_RRD_MODE=badconfig expect "start with a bad config" 1 "bad config" start
[ ! -e "$PIDFILE" ] || fail "start with a bad config made a pid file"

# A server that fails at start: the exit is 1 and the output and the log are shown.
FAKE_RRD_MODE=crash expect "start of a failing server" 1 "boom" start
grep -q "fake rrd failed" "$WORK/out.log" || fail "the failure did not show the log"

# A server that ignores SIGTERM: stop waits, then fails; --force ends it.
FAKE_RRD_MODE=stuck expect "start of a stuck server" 0 "started" start
pid3=$(pid_now)
expect "stop of a stuck server" 4 "still running" --stop-timeout 1 stop
alive "$pid3" || fail "stop without --force killed the server"
expect "forced stop" 0 "killed" --stop-timeout=1 --force stop
alive "$pid3" && fail "--force left the process"
[ ! -e "$PIDFILE" ] || fail "--force left the pid file"

# A stale pid file is not a running server.
echo 999999 > "$PIDFILE"
expect "status with a stale pid file" 3 "stale" status
expect "stop with a stale pid file" 0 "not running" stop
[ ! -e "$PIDFILE" ] || fail "stop left the stale pid file"

# A pid file that names a live process that is not rrd: never signal it. This needs a way to read
# the process name, which some sandboxes do not give.
if [ -r /proc/self/comm ] || ps -p $$ -o comm= > /dev/null 2>&1; then
	sleep 30 &
	other=$!
	echo "$other" > "$PIDFILE"
	expect "status with another process" 3 "not running" status
	expect "stop with another process" 0 "not running" stop
	alive "$other" || fail "stop killed a process that is not rrd"
	kill "$other" 2> /dev/null
	wait "$other" 2> /dev/null
else
	echo "rr_ctl: skipped the check of a process that is not rrd (no way to read process names)"
fi

if [ "$FAILS" -ne 0 ]; then
	echo "rr_ctl: $FAILS failure(s)" >&2
	exit 1
fi

echo "rr_ctl: ok"
