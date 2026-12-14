#!/bin/bash
# Run from the repository root after make.
set -eu
root=$PWD
dir=$(mktemp -d)
cd "$dir"
port=${PORT:-5271}
client() { "$root/client" 127.0.0.1 "$port" "$@"; }
cleanup() {
    if [[ -n ${w:-} ]]; then kill "$w" 2>/dev/null || true; wait "$w" || true; fi
    kill "$s" 2>/dev/null || true
    wait "$s" || true
    cat events worker
    rm -rf "$dir"
}
"$root/server" "$port" >events 2>&1 & s=$!
trap cleanup EXIT
sleep .2
"$root/worker" 127.0.0.1 "$port" 1 >worker 2>&1 & w=$!
sleep .2
await_line() {
    for ((i=0;i<140;i++)); do
        grep -Fq "$1" events && return
        sleep .05
    done
    echo "Missing $1"; exit 1
}
a=$(client submit "printf first; sleep 6; printf last" 20)
b=$(client submit "sleep 1; echo short" 10)
await_line "run $b worker=0 Q0"
[[ $(client status "$a") == "$a RUNNING" ]]
pid=$(awk '/started, pid/{print $5;exit}' worker | tr -d ,)
[[ $(ps -o stat= -p "$pid") == T* ]]
await_line "resume $a worker=0 Q1"
await_line "job finished $a DONE 0"
[[ $(client fetch "$a") == firstlast && $(client fetch "$b") == short ]]
[[ $(grep -c "^STATE $a RUNNING" jobs.log) == 1 ]]
c=$(client submit "sleep 25" 35)
d=$(client submit "sleep 2" 10)
await_line "run $d worker=0 Q0"
[[ $(client cancel "$c") == "$c CANCELLED" ]]
e=$(client submit 'echo next' 10)
sleep .3
[[ $(client status "$e") == "$e QUEUED" ]]
await_line "job finished $e DONE 0"
echo "MLFQ checks passed"
