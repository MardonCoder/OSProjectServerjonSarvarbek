#!/bin/bash
# Details 1, rows 1-12. Run after make, with port 5000 free.
#every row uses the command and the timing of the table in details 1 section 5.4
set -eu
export LC_ALL=C
root=$PWD
tmp=$(mktemp -d)
cd "$tmp"
for exe in client server worker; do ln -s "$root/$exe" .; done
c() { ./client 127.0.0.1 5000 "$@"; }
cleanup() {
    for pid in ${n:-} ${w:-} ${s:-}; do kill "$pid" 2>/dev/null || true; done
    wait || true
    if [[ $1 != 0 ]]; then tail -30 events worker.log; fi
    rm -rf "$tmp"
}
trap 'cleanup $?' EXIT

#extra (details 1 section 5.2),no server yet: error on stderr and exit code 3
rc=0
msg=$(c status T9-1 2>&1 >/dev/null) || rc=$?
[[ $rc == 3 && $msg == "client: cannot connect to 127.0.0.1:5000" ]]
echo 'extra ok: client without a server exits 3'

#row 1,three executables and both start lines as the first line of each log
[[ -x server && -x worker && -x client ]]
./server 5000 >events 2>&1 & s=$!
sleep .25
./worker 127.0.0.1 5000 1 >worker.log 2>&1 & w=$!
sleep .25
[[ $(head -1 events) == 'server: listening on port 5000' ]]
[[ $(head -1 worker.log) == 'worker: connected to 127.0.0.1:5000, K=1' ]]
echo 'row 1 ok'

#row 2,echo hello; 2 s later status and fetch
a=$(c submit "echo hello" 10)
sleep 2
[[ $(c status "$a") == "$a DONE 0" && $(c fetch "$a") == hello ]]
echo 'row 2 ok'

#row 3,exit 3 and ls /nonexistent; status and fetch of both
a=$(c submit "exit 3" 10)
b=$(c submit "ls /nonexistent" 10)
sleep 1
[[ $(c status "$a") == "$a DONE 3" && $(c status "$b") == "$b DONE 2" ]]
[[ -z $(c fetch "$a") ]]
c fetch "$b" | grep -q 'No such file'
echo 'row 3 ok'

#row 4,sleep 100 with timeout 2; 4 s later killed timeout and no sleep 100 left
a=$(c submit "sleep 100" 2)
sleep 4
[[ $(c status "$a") == "$a KILLED TIMEOUT" ]]
[[ $(pgrep -xfc 'sleep 100' || true) == 0 ]]
echo 'row 4 ok'

#row 5,sleep 30; 1 s later running; cancel; cancelled; no sleep 30 left
a=$(c submit "sleep 30" 60)
sleep 1
[[ $(c status "$a") == "$a RUNNING" ]]
[[ $(c cancel "$a") == "$a CANCELLED" && $(c status "$a") == "$a CANCELLED" ]]
sleep .2
[[ $(pgrep -xfc 'sleep 30' || true) == 0 ]]
echo 'row 5 ok'

#row 6,k=1 and three sleep 3: never more than one running,all done 0 within 12 s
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
echo 'row 6 ok'

#row 7,eight clients in the same second: 8 different ids within 2 s,8 done 0 within 25 s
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
echo 'row 7 ok'

#row 8,nc connects and types nothing; meanwhile a submit gets its id within 2 s
nc 127.0.0.1 5000 </dev/null >/dev/null & n=$!
sleep .2
t=$(date +%s%N)
a=$(c submit "echo x" 10)
(( $(date +%s%N)-t < 2000000000 ))
[[ $a == T9-* ]]
kill -0 "$n"    #nc is still connected,so the silent client was really there
kill "$n"; wait "$n" || true; unset n
echo 'row 8 ok'

#row 9,an id the server never issued: unknown,exit code 2 (ours and the table's example)
for id in T9-99999 T12-99999; do
    rc=0
    msg=$(c status "$id") || rc=$?
    [[ $rc == 2 && $msg == "$id UNKNOWN" ]]
done
echo 'row 9 ok'

#extra (mardon issue 5),a client that dies in the middle of a line does not stop the server
printf 'CLIENT SUBMIT 10 0 echo broken' | nc -N 127.0.0.1 5000 || true
sleep .2
kill -0 "$s"
grep -Fq 'client died mid-request' events
echo 'extra ok: broken frame dropped,server alive'

#row 10,no child of the worker in state z (zombie)
sleep .4
ps -o pid,ppid,stat,comm --ppid "$w" >children || true
[[ -z $(awk 'NR > 1 && $3 ~ /^Z/' children) ]]
echo 'row 10 ok'

#row 11,descriptor count of server and worker before and after 100 echo hi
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
echo 'row 11 ok'

#row 12,sleep 30; 1 s later sigterm to the worker (exits within 2 s); 2 s later killed signal 9
a=$(c submit "sleep 30" 60)
sleep 1
t=$(date +%s%N)
kill -TERM "$w"; wait "$w"; unset w
(( $(date +%s%N)-t < 2000000000 ))
sleep 2
[[ $(c status "$a") == "$a KILLED SIGNAL 9" ]]
[[ $(pgrep -xfc 'sleep 30' || true) == 0 ]]
#row 12,sigterm to the server: it exits within 2 s,and a new server on port 5000 starts right after
t=$(date +%s%N)
kill -TERM "$s"; wait "$s"
(( $(date +%s%N)-t < 2000000000 ))
./server 5000 >again 2>&1 & s=$!
grep -Fx 'server: shutting down' events
sleep .4
if grep -q 'Address already in use' again; then exit 1; fi
[[ $(head -1 again) == 'server: listening on port 5000' ]]
echo 'row 12 ok'
echo 'rows 1-12 passed'
