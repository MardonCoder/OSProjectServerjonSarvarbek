#!/bin/bash
# Details 1, rows 1-12. Run after make, with port 5000 free.
set -eu
export LC_ALL=C
root=$PWD
tmp=$(mktemp -d)
cd "$tmp"
for exe in client server worker; do ln -s "$root/$exe" .; done
c() { ./client 127.0.0.1 5000 "$@"; }
cleanup() {
    for pid in ${w:-} ${s:-}; do kill "$pid" 2>/dev/null || true; done
    wait || true
    if [[ $1 != 0 ]]; then tail -30 events worker.log; fi
    rm -rf "$tmp"
}
trap 'cleanup $?' EXIT
./server 5000 >events 2>&1 & s=$!
sleep .25
./worker 127.0.0.1 5000 1 >worker.log 2>&1 & w=$!
sleep .25
grep -Fx 'server: listening on port 5000' events
grep -Fx 'worker: connected to 127.0.0.1:5000, K=1' worker.log
a=$(c submit "echo hello" 10)
sleep 2
[[ $(c status "$a") == "$a DONE 0" && $(c fetch "$a") == hello ]]
a=$(c submit "exit 3" 10)
b=$(c submit "ls /nonexistent" 10)
sleep 1
[[ $(c status "$a") == "$a DONE 3" && $(c status "$b") == "$b DONE 2" ]]
c fetch "$b" | grep 'No such file'
a=$(c submit "sleep 100" 2)
sleep 4
[[ $(c status "$a") == "$a KILLED TIMEOUT" ]]
[[ $(pgrep -xfc 'sleep 100' || true) == 0 ]]
a=$(c submit "sleep 30" 60)
sleep 1
[[ $(c status "$a") == "$a RUNNING" ]]
[[ $(c cancel "$a") == "$a CANCELLED" && $(c status "$a") == "$a CANCELLED" ]]
sleep .2
[[ $(pgrep -xfc 'sleep 30' || true) == 0 ]]
echo 'Rows 1-5 passed'
start=$SECONDS
for i in {1..3}; do id[i]=$(c submit "sleep 3" 10); done
while true; do
    [[ $(pgrep -xfc 'sleep 3' || true) -le 1 ]]
    done_count=0
    for i in {1..3}; do
        if [[ $(c status "${id[i]}") == "${id[i]} DONE 0" ]]; then ((++done_count)); fi
    done
    (( SECONDS-start <= 12 ))
    if (( done_count == 3 )); then break; fi
    sleep .5
done
echo 'Row 6 passed'
t=$(date +%s%N)
start=$SECONDS
for i in {1..8}; do c submit "sleep 2" 10 >"id$i" & p[i]=$!; done
for i in {1..8}; do wait "${p[i]}"; done
(( $(date +%s%N)-t < 2000000000 ))
[[ $(sort -u id* | grep -c '^T9-[0-9]*$') == 8 ]]
for i in {1..8}; do
    a=$(cat "id$i")
    until [[ $(c status "$a") == "$a DONE 0" ]]; do
        (( SECONDS-start < 25 ))
        sleep .2
    done
done
echo 'Row 7 passed'
# Hold a real TCP connection open without sending any bytes.
exec 3<>/dev/tcp/127.0.0.1/5000
t=$(date +%s%N)
a=$(c submit "echo x" 10)
(( $(date +%s%N)-t < 2000000000 ))
exec 3>&-
rc=0
msg=$(c status T12-99999) || rc=$?
[[ $rc == 2 && $msg == "T12-99999 UNKNOWN" ]]
sleep .4
ps -o pid,ppid,stat,comm --ppid "$w" >children || true
if grep -q ' Z' children; then exit 1; fi
echo 'Rows 8-10 passed'
fds() { ls "/proc/$1/fd" | wc -l; }
before="$(fds "$s") $(fds "$w")"
for i in {1..100}; do a=$(c submit "echo hi" 10); done
start=$SECONDS
until [[ $(c status "$a") == "$a DONE 0" ]]; do
    (( SECONDS-start < 30 ))
    sleep .2
done
sleep .4
after="$(fds "$s") $(fds "$w")"
echo "Row 11 descriptors (server worker) $before -> $after"
[[ $before == "$after" ]]
a=$(c submit "sleep 30" 60)
sleep 1
t=$(date +%s%N)
kill -TERM "$w"; wait "$w"; unset w
(( $(date +%s%N)-t < 2000000000 ))
sleep 2
[[ $(c status "$a") == "$a KILLED SIGNAL 9" ]]
[[ $(pgrep -xfc 'sleep 30' || true) == 0 ]]
t=$(date +%s%N)
kill -TERM "$s"; wait "$s"; unset s
(( $(date +%s%N)-t < 2000000000 ))
grep -Fx 'server: shutting down' events
./server 5000 >again 2>&1 & s=$!
sleep .4
grep -Fx 'server: listening on port 5000' again
echo 'Row 12 passed'
