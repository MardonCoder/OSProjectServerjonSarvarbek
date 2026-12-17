#!/bin/bash
# Details 2 row 13: the server is killed with kill -9 in the middle of a job and started again.
# Nothing that got an id is lost. Run from the repository root after make:   bash tests/restart_test.sh
export LC_ALL=C
set -eu
root=$PWD
tmp=$(mktemp -d)
cd "$tmp"
for exe in server worker client; do ln -s "$root/$exe" .; done
cleanup() {
    for pid in ${W:-} ${S:-}; do kill "$pid" 2>/dev/null || true; done
    wait || true
    rm -rf "$tmp"
}
trap cleanup EXIT
P=${PORT:-5000}
C="./client 127.0.0.1 $P"
LOG=restart_test
fail=0
check() { if [ "$2" == "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected [$3] got [$2]"; fail=1; fi; }

#row 13,delete jobs.log; start server and worker k=1
rm -f jobs.log
./server "$P" > $LOG.server1 2>&1 & S=$!
sleep 0.3
./worker 127.0.0.1 "$P" 1 > $LOG.worker1 2>&1 & W=$!
sleep 0.3

#row 13,a; 2 s later b and c; 1 s later the crash
A=$($C submit "echo a" 10); sleep 2
B=$($C submit "sleep 4" 20)
CC=$($C submit "echo c" 10)
sleep 1
check "before the crash"     "$($C status "$B") | $($C status "$CC")" "$B RUNNING | $CC QUEUED"

kill -9 "$S"
# The worker may already have exited after losing its server connection.
kill -TERM "$W" 2>/dev/null || true
wait $S $W 2>/dev/null || true
unset S W
#row 13,once both have exited: server first,then worker; 12 s later the checks
./server "$P" > $LOG.server2 2>&1 & S=$!
sleep 0.3
./worker 127.0.0.1 "$P" 1 > $LOG.worker2 2>&1 & W=$!
sleep 12

check "row 13 status"        "$($C status "$A") | $($C status "$B") | $($C status "$CC")" "$A DONE 0 | $B DONE 0 | $CC DONE 0"
check "row 13 fetch"         "$($C fetch "$A") | $($C fetch "$CC")" "a | c"
D=$($C submit "echo d" 10)
check "row 13 d is new"      "$(echo "$A $B $CC" | grep -cw -- "$D" || true)" "0"
check "row 13 ids continue"  "$D" "T9-4"
check "replay line"          "$(sed -n 2p $LOG.server2)" "server: jobs.log replayed, 3 job(s), 1 back to QUEUED"
check "B ran twice"          "$(grep -c "^STATE $B RUNNING" jobs.log)" "2"

kill -TERM $W; wait $W
kill -TERM $S; wait $S
unset S W
[ $fail = 0 ] && echo "all restart tests passed" || { echo "jobs.log:"; cat jobs.log; echo "server log:"; cat $LOG.server2; }

exit $fail
