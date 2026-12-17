# Fair notes: short answers with file and line

Run every command from the repository root on Ubuntu.

## "Show me a fresh clone building, and where the trace in your report came from."

```sh
cd /tmp && rm -rf t9 && git clone https://github.com/MardonCoder/OSProjectServerjonSarvarbek.git t9 && cd t9
make
ls server worker client
bash tests/mlfq.sh
```

- `make` needs only `build-essential` (gcc and make). The Makefile builds with `-Wall -pthread`.
- The trace in report section 3 is the server's log from `tests/mlfq.sh`. The script
  prints that log (its `events` file) at the end: `tests/mlfq.sh:13`.
- The lines come from `printf` calls in the server: `run`/`resume` at `src/server.c:246`,
  `paused` at `src/server.c:288`, `job finished` at `src/server.c:341`.
- The script also checks the trace instead of only printing it: `tests/mlfq.sh:30`
  (T9-2 runs in Q0 while T9-1 waits), `tests/mlfq.sh:33` (`ps` shows T9-1's shell
  stopped, state `T`), `tests/mlfq.sh:34` (T9-1 resumes in Q1).

## "Run the test that proves no descriptor leaks. Which check would have caught last week's bug?"

```sh
bash tests/contract.sh
```

- Row 11 at `tests/contract.sh:129`: it counts the files in `/proc/<pid>/fd` (one
  entry per open descriptor) for the server and for the worker, submits 100
  `echo hi` jobs, counts again and fails if a number changed. It prints
  `Row 11 descriptors (server worker) X Y -> X Y`.
- Row 10 at `tests/contract.sh:123`: `ps -o pid,ppid,stat,comm --ppid <worker pid>`
  must show no child in state `Z` (zombie: a finished child the worker has not
  collected with `waitpid`).
- Last week's bug (report section 5): the server could not save `out/T9-2` but still
  wrote `STATE T9-2 DONE 0`. The check that catches it is `tests/recovery.sh:71-76`:
  it puts a directory at `out/T9-3` so the save fails, then requires the server to
  stop (`wait_failed_server`, exit code 1) and the last journal line to still be
  `STATE T9-3 RUNNING`. With the old code the last line would be `STATE T9-3 DONE 0`.
  The fix is `src/server.c:193-195`.

## "Start eight clients at once."

```sh
./server 5000 & ./worker 127.0.0.1 5000 1 &
for i in 1 2 3 4 5 6 7 8; do ./client 127.0.0.1 5000 submit "sleep 2" 10 & done; wait
```

- Eight different ids come back at once (the server has one thread per connection).
  With K=1 the jobs run one after another, so the last one is DONE 0 after about 16 s.
- Automatic version: row 7 at `tests/contract.sh:81`. It requires 8 different ids
  within 2 s and 8 × `DONE 0` within 25 s.

## "Kill a worker in the middle of a job."

Two cases, both tested in `tests/disconnect_test.sh`:

- `kill -TERM <worker pid>` (row 12): the worker kills the job's whole process group
  (`src/worker.c:291`, the minus sign in `kill(-pid, ...)` means the group), collects
  it, reports `KILLED SIGNAL 9` and exits within 2 s. Status then shows
  `T9-n KILLED SIGNAL 9`. Test: `tests/disconnect_test.sh:31`, and row 12 at
  `tests/contract.sh:144`.
- `kill -9 <worker pid>`: the worker cannot react (SIGKILL cannot be caught). The
  server sees the connection close, puts the running job back to `QUEUED` and prints
  `server: worker 0 disconnected, 1 job(s) back to QUEUED` (`src/server.c:348-362`).
  A new worker runs the job again from the start. Test: `tests/disconnect_test.sh:50-62`.
  Honest limit: after kill -9 the job's own process keeps running on that machine,
  because nobody was left to kill it; the test removes it with `pkill`
  (`tests/disconnect_test.sh:56`).

## "Kill the server in the middle of a job." (row 13)

```sh
bash tests/restart_test.sh
```

- `kill -9` on the server at `tests/restart_test.sh:36`. After the restart the server
  prints `server: jobs.log replayed, 3 job(s), 1 back to QUEUED`
  (`src/server.c:532`): the job that was RUNNING is queued again, finished jobs keep
  their output in `out/<id>`. Check at `tests/restart_test.sh:52`.
- Every new id and state is written to `jobs.log` and synced to disk with `fsync`
  before the client gets an answer (`journal_append` in `src/journal.h`).
