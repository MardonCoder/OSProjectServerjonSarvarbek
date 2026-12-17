#!/bin/bash
# Server + worker + client together: what happens to running jobs when a worker leaves.
# Covers Details 1 §5.4 row 12 (worker gets SIGTERM) and a worker that vanishes (kill -9).
# Run from the repository root after make:   bash tests/disconnect_test.sh
export LC_ALL=C
P=${PORT:-5098}
#work in a temporary directory,so jobs.log and out/ never land in the repository
root=$PWD
tmp=$(mktemp -d)
cd "$tmp" || exit 1
for exe in server worker client; do ln -s "$root/$exe" .; done
trap 'cd /; rm -rf "$tmp"' EXIT
C="./client 127.0.0.1 $P"
LOG=$tmp/disconnect_test
fail=0
check() { if [ "$2" == "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected [$3] got [$2]"; fail=1; fi; }
alive() { kill -0 "$1" 2>/dev/null && echo alive || echo gone; }
ms_since() { echo $(( ($(date +%s%N) - $1) / 1000000 )); }

./server "$P" > $LOG.server 2>&1 & S=$!
sleep 0.3
./worker 127.0.0.1 "$P" 1 > $LOG.w1 2>&1 & W=$!
sleep 0.3

id=$($C submit "echo hello" 10); sleep 1
check "echo hello"            "$($C status "$id") | $($C fetch "$id")" "$id DONE 0 | hello"

# §5.4 row 12: SIGTERM to the worker in the middle of a job
id=$($C submit "sleep 30" 60); sleep 1
check "slot freed, running"   "$($C status "$id")" "$id RUNNING"
kill -TERM $W; sleep 2
check "row 12 status"         "$($C status "$id")" "$id KILLED SIGNAL 9"
check "row 12 nothing runs"   "$(pgrep -xfc 'sleep 30')" "0"
check "row 12 worker exited"  "$(alive $W)" "gone"
check "server still up"       "$(alive $S)" "alive"

# no worker now: a new job waits, and a silent client does not block a submit
nc 127.0.0.1 "$P" < /dev/null > /dev/null & N=$!
sleep 0.3
t=$(date +%s%N)
id2=$($C submit "echo after" 10)
check "silent client ignored" "$(( $(ms_since $t) < 2000 ))" "1"
check "queued, no worker"     "$($C status "$id2")" "$id2 QUEUED"

# a new worker gets the queued job
./worker 127.0.0.1 "$P" 1 > $LOG.w2 2>&1 & W=$!
sleep 1
check "new worker runs it"    "$($C status "$id2")" "$id2 DONE 0"

# a worker that vanishes without a report: its running job goes back to QUEUED
id3=$($C submit "sleep 31" 60); sleep 1
check "running on worker 2"   "$($C status "$id3")" "$id3 RUNNING"
{ kill -9 $W; wait $W; } 2>/dev/null
sleep 0.3
check "back to QUEUED"        "$($C status "$id3")" "$id3 QUEUED"
pkill -xf "sleep 31"          # kill -9 left the job behind: the worker had no chance to kill it
./worker 127.0.0.1 "$P" 1 > $LOG.w3 2>&1 & W=$!
sleep 1
check "runs again"            "$($C status "$id3")" "$id3 RUNNING"
check "cancel"                "$($C cancel "$id3")" "$id3 CANCELLED"
sleep 0.5
check "cancel killed it"      "$(pgrep -xfc 'sleep 31')" "0"
check "status after cancel"   "$($C status "$id3")" "$id3 CANCELLED"
kill -TERM $W; wait $W
kill $N 2>/dev/null

# §5.4 row 12, second half: SIGTERM to the server, and a new one starts at once on the same port
t=$(date +%s%N); kill -TERM $S; wait $S
check "server exits in 2 s"   "$(( $(ms_since $t) < 2000 ))" "1"
check "shutdown line"         "$(tail -n 1 $LOG.server)" "server: shutting down"
./server "$P" > $LOG.server2 2>&1 & S=$!
sleep 0.3
check "restart, same port"    "$(head -n 1 $LOG.server2)" "server: listening on port $P"
kill -TERM $S; wait $S

[ $fail = 0 ] && echo "all disconnect tests passed" || { echo "server log:"; cat $LOG.server; }
exit $fail
