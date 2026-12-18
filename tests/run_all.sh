#!/bin/bash
#runs make and then every test script,one after another
#usage from the repository root: bash tests/run_all.sh   (or: make test)
export LC_ALL=C
cd "$(dirname "$0")/.." || exit 1

#each script and the port its server or fake server listens on
scripts="contract.sh:5000 restart_test.sh:5000 recovery.sh:5273 mlfq.sh:5271 worker_test.sh:5099 disconnect_test.sh:5098"
#our processes only: the three programs and the sleep jobs the tests submit
#(a plain "server|worker|sleep" also matches system processes,e.g. kworker kernel threads)
ours='^(\./|/[^ ]*/)?(server [0-9]+$|worker [^ ]+ [0-9]+( [0-9]+)?$|client [^ ]+ [0-9]+ (submit|status|cancel|fetch)( |$))|^sleep [0-9.]+$'
pass=0
fail=0
git_before=$(git status --porcelain 2>/dev/null)

#a port is busy if something accepts a connection on it
port_busy() { (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null; }

#build
if out=$(make 2>&1); then
    echo "PASS make"
else
    echo "FAIL make"
    echo "$out" | tail -n 20 | sed 's/^/    /'
    exit 1
fi

for entry in $scripts; do
    name=${entry%%:*}
    port=${entry##*:}
    #wait up to 30 s for the port to be free
    for i in $(seq 60); do
        port_busy "$port" || break
        sleep .5
    done
    if port_busy "$port"; then
        echo "FAIL $name (port $port is still in use)"
        fail=$((fail + 1))
        continue
    fi
    if out=$(bash "tests/$name" 2>&1); then
        echo "PASS $name"
        pass=$((pass + 1))
    else
        echo "FAIL $name"
        echo "$out" | tail -n 20 | sed 's/^/    /'
        fail=$((fail + 1))
    fi
done

#nothing may be left behind
left=$(pgrep -af "$ours")
if [ -n "$left" ]; then
    echo "FAIL leftovers: these processes are still running"
    echo "$left" | sed 's/^/    /'
    fail=$((fail + 1))
fi
if [ -e jobs.log ] || [ -e out ]; then
    echo "FAIL leftovers: jobs.log or out/ in the repository root"
    fail=$((fail + 1))
fi
if [ "$(git status --porcelain 2>/dev/null)" != "$git_before" ]; then
    echo "FAIL leftovers: git status changed during the tests"
    git status --porcelain | sed 's/^/    /'
    fail=$((fail + 1))
fi

echo "summary: $pass of 6 scripts passed, $fail failure(s)"
[ "$fail" = 0 ]
