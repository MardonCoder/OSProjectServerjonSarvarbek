#!/bin/bash
# Details 2 row 13: the server is killed with kill -9 in the middle of a job and started again.
# Nothing that got an id is lost. Run from the repository root after make:   bash tests/restart_test.sh
export LC_ALL=C
P=${PORT:-5097}
C="./client 127.0.0.1 $P"
LOG=/tmp/restart_test
fail=0
check() { if [ "$2" == "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected [$3] got [$2]"; fail=1; fi; }

rm -rf jobs.log out
./server "$P" > $LOG.server1 2>&1 & S=$!
sleep 0.3
./worker 127.0.0.1 "$P" 1 > $LOG.worker1 2>&1 & W=$!
sleep 0.3

A=$($C submit "echo a" 10); sleep 2
B=$($C submit "sleep 4" 20)
CC=$($C submit "echo c" 10)
X=$($C submit "echo x" 10); $C cancel "$X" > /dev/null     # cancelled while QUEUED: must stay CANCELLED
sleep 1
check "before the crash"     "$($C status "$B") | $($C status "$CC")" "$B RUNNING | $CC QUEUED"

kill -9 $S; kill -TERM $W 2>/dev/null
wait $S $W 2>/dev/null
./server "$P" > $LOG.server2 2>&1 & S=$!
sleep 0.3
./worker 127.0.0.1 "$P" 1 > $LOG.worker2 2>&1 & W=$!
sleep 12

check "row 13 status"        "$($C status "$A") | $($C status "$B") | $($C status "$CC")" "$A DONE 0 | $B DONE 0 | $CC DONE 0"
check "row 13 fetch"         "$($C fetch "$A") | $($C fetch "$CC")" "a | c"
D=$($C submit "echo d" 10)
check "row 13 ids continue"  "$D" "T9-5"
check "cancelled kept"       "$($C status "$X")" "$X CANCELLED"
check "replay line"          "$(sed -n 2p $LOG.server2)" "server: jobs.log replayed, 4 job(s), 1 back to QUEUED"
check "B ran twice"          "$(grep -c "^STATE $B RUNNING" jobs.log)" "2"

kill -TERM $W; wait $W
kill -TERM $S; wait $S
[ $fail = 0 ] && echo "all restart tests passed" || { echo "jobs.log:"; cat jobs.log; echo "server log:"; cat $LOG.server2; }
rm -rf jobs.log out
exit $fail
