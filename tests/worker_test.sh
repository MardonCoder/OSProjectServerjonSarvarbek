#!/bin/bash
# Tests the worker alone: nc plays the server, so the real server is not needed.
# Run from the repository root after make:   bash tests/worker_test.sh
export LC_ALL=C
PORT=${PORT:-5099}
LOG=/tmp/worker_test.log
fail=0
check() { if [ "$2" == "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected [$3] got [$2]"; fail=1; fi; }

coproc SRV { nc -l "$PORT"; }
exec 3<&"${SRV[0]}" 4>&"${SRV[1]}"    # own copies: bash drops SRV[] when nc exits
sleep 0.5
./worker 127.0.0.1 "$PORT" 2 > "$LOG" 2>&1 &
W=$!

send() { printf '%s\n' "$1" >&4; }
# read one "WORKER REPORT <id> <status> <len>" and its <len> bytes into RID RST ROUT
report() {
    RID=""; RST="no report"; ROUT=""
    read -r -t 10 _ _ RID RST RLEN <&3 || return
    if [ "$RLEN" -gt 0 ]; then read -r -N "$RLEN" -t 5 ROUT <&3; fi
}
run() { send "JOB RUN $1"; report; }

read -r -t 5 hello <&3
check "hello"           "$hello"                "WORKER HELLO 2"
check "start line"      "$(head -n 1 "$LOG")"   "worker: connected to 127.0.0.1:$PORT, K=2"

run "T9-1 10 echo hello";           check "echo hello"   "$RID $RST|$ROUT" "T9-1 DONE:0|hello"$'\n'
run "T9-2 10 exit 3";               check "exit 3"       "$RST" "DONE:3"
run "T9-3 10 ls /nonexistent";      check "stderr kept"  "$RST $(grep -c 'No such file' <<< "$ROUT")" "DONE:2 1"
run "T9-4 10 kill -9 \$\$";         check "other signal" "$RST" "KILLED:SIGNAL:9"
run "T9-5 10 yes | head -n 1";      check "SIGPIPE ok"   "$RST|$ROUT" "DONE:0|y"$'\n'
run "T9-6 10 yes | head -c 200000"; check "64 KiB cap"   "$RST ${#ROUT}" "DONE:0 65536"

t=$(date +%s%N)
run "T9-7 1 sleep 100"
check "timeout"         "$RST $(( ($(date +%s%N) - t) / 1000000 < 1500 ))" "KILLED:TIMEOUT 1"
check "timeout kill"    "$(pgrep -xfc 'sleep 100')" "0"

send "JOB RUN T9-8 60 sleep 30"; sleep 0.5; send "JOB CANCEL T9-8"; report
check "cancel"          "$RID $RST $(pgrep -xfc 'sleep 30')" "T9-8 CANCELLED 0"

run "T9-9 10 sleep 50 & echo bg";   check "background killed" "$RST $(pgrep -xfc 'sleep 50')" "DONE:0 0"

t=$(date +%s%N)
send "JOB RUN T9-10 10 sleep 1"; send "JOB RUN T9-11 10 sleep 1"; report; a=$RST; report
check "K=2 in parallel" "$a $RST $(( ($(date +%s%N) - t) / 1000000 < 1800 ))" "DONE:0 DONE:0 1"

fds=$(ls /proc/$W/fd | wc -l)
for i in $(seq 1 50); do run "L$i 10 echo hi"; done
check "no fd leak"      "$(ls /proc/$W/fd | wc -l)" "$fds"
check "no zombies"      "$(ps -o stat= --ppid $W | grep -c Z)" "0"

send "JOB RUN T9-12 60 sleep 30"; sleep 0.5
t=$(date +%s%N); kill -TERM $W; report
check "SIGTERM"         "$RID $RST $(pgrep -xfc 'sleep 30')" "T9-12 KILLED:SIGNAL:9 0"
wait $W 2>/dev/null
check "exit within 2 s" "$(( ($(date +%s%N) - t) / 1000000 < 2000 ))" "1"

kill $SRV_PID 2>/dev/null
[ $fail = 0 ] && echo "all worker tests passed" || { echo "worker log:"; cat "$LOG"; }
exit $fail
