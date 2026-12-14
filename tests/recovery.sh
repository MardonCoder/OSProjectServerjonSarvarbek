#!/bin/bash
# Run from the project root after make. All files belong to this test.
set -eu
root=$PWD
tmp=$(mktemp -d)
cd "$tmp"
port=${PORT:-5273}
c() { "$root/client" 127.0.0.1 "$port" "$@"; }
server() {
    "$root/server" "$port" >>events 2>&1 & s=$!
    for i in {1..100}; do
        if [[ $(c status T9-0 2>/dev/null || true) == "T9-0 UNKNOWN" ]]; then return; fi
        if ! kill -0 "$s" 2>/dev/null; then break; fi
        sleep .05
    done
    echo "Server did not start"; exit 1
}
worker() { "$root/worker" 127.0.0.1 "$port" 1 >>events 2>&1 & w=$!; sleep .2; }
wait_state() {
    local id=$1 state=$2
    for i in {1..100}; do
        if [[ $(c status "$id") == "$id $state" ]]; then return; fi
        sleep .05
    done
    echo "Expected $id $state"; exit 1
}
wait_failed_server() {
    for i in {1..100}; do if ! kill -0 "$s" 2>/dev/null; then break; fi; sleep .05; done
    if kill -0 "$s" 2>/dev/null; then echo "Server did not stop"; exit 1; fi
    local rc=0
    wait "$s" || rc=$?
    [[ $rc == 1 ]]
    unset s
    wait "$w" || true; unset w
}
cleanup() {
    for pid in ${w:-} ${s:-}; do kill "$pid" 2>/dev/null || true; done
    wait || true
    cat events
    rm -rf "$tmp"
}
trap cleanup EXIT
server
a=$(c submit "printf 'a\\000b'; exit 3" 10)
b=$(c submit "echo never" 10)
[[ $(c cancel "$b") == "$b CANCELLED" ]]
worker
wait_state "$a" "DONE 3"
kill -9 "$s"; wait "$s" 2>/dev/null || true; unset s
wait "$w" || true; unset w
printf 'STATE %s TYPO\nSTATE %s RUNNING\n' "$a" "$b" >>jobs.log
# Damaged submissions must not consume the next id.
{
    printf 'SUBMIT T9-3 4294967297 0 echo overflow\n'
    printf 'SUBMIT T9-3 10 0 echo bad\000record\n'
    printf 'SUBMIT T9-3 10 0 echo %05000d\n' 0
    printf 'SUBMIT T9-3 5 0 torn'
} >>jobs.log
server
[[ $(c status "$a") == "$a DONE 3" && $(c status "$b") == "$b CANCELLED" ]]
printf 'a\000b' >expected
c fetch "$a" >actual
cmp expected actual
[[ ! -s out/$b && -f out/$b ]]
[[ $(grep -ac "^SUBMIT $a " jobs.log) == 1 ]]
[[ $(grep -ac "^SUBMIT $b " jobs.log) == 1 ]]
if grep -aqF 'SUBMIT T9-3 5 0 torn' jobs.log; then
    echo "Torn record was not removed"; exit 1
fi
# Force rename to fail by putting a directory at the output name.
mkdir out/T9-3
d=$(c submit "echo retry" 10)
[[ $d == T9-3 ]]
worker
wait_failed_server
[[ $(tail -1 jobs.log) == "STATE $d RUNNING" ]]
rmdir out/T9-3
# A malformed final state must not stop a previously running job from retrying.
printf 'STATE %s DONE3\nSTATE %s KILLED SIGNAL9\nSTATE T9-4294967299 DONE 99\n' "$d" "$d" >>jobs.log
server
[[ $(c status "$d") == "$d QUEUED" ]]
worker
wait_state "$d" "DONE 0"
[[ $(c fetch "$d") == retry ]]

# A failed write to the temporary file must also leave the job recoverable.
mkdir out/T9-4.tmp
e=$(c submit "echo saved" 10)
[[ $e == T9-4 ]]
wait_failed_server
[[ $(tail -1 jobs.log) == "STATE $e RUNNING" ]]
rmdir out/T9-4.tmp
server
[[ $(c status "$e") == "$e QUEUED" ]]
worker
wait_state "$e" "DONE 0"
[[ $(c fetch "$e") == saved && ! -e out/T9-4.tmp ]]
echo "Recovery checks passed"
