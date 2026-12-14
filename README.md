# OSProjectServerjonSarvarbek — Team 9

* U2410084 Gaybdjanova Alina - Durability and recovery (Team lead)
* U2410113 Kolesnikov Ilya   - Scheduler and policy
* U2410080 Fayzullaev Mardon - Protocol and client
* U2410093 Irgasheva Laylo   - Operations, report and tests
* U2410100 Jabbarov Iskander - Worker and limits


# Wire Protocol Specification (One-Page Contract)

## 1. Transport & Framing
- Transport: TCP between Client-Server and Worker-Server (workers initiate connection to server).
- Framing: Every message is a single ASCII line ending with `\n` (LF), read in a byte-by-byte or buffered loop until `\n`.
- Binary bodies: The successful `FETCH` reply and the `WORKER REPORT` message have a header ending with LF, followed immediately by the announced number of raw output bytes (up to 65536 bytes / 64 KiB), with no trailing delimiter.
- If a peer closes the connection (EOF) before sending `\n` (or before all `<byte_length>` bytes of a payload arrive), the message is discarded as a broken frame.

## 2. Client <-> Server Messages

### 2.1 SUBMIT
- Request:  `CLIENT SUBMIT <timeout_sec> <priority> <command_string>\n`
  - `<timeout_sec>`: integer >= 1
  - `<priority>`: integer 0..9 (default 0)
  - `<command_string>`: raw shell command (everything after the space following `<priority>` up to `\n`)
- Response: `ID <job_id>\n` (e.g., `ID T9-1\n`) -> Client prints `<job_id>` to stdout, exits 0.

### 2.2 STATUS
- Request:  `CLIENT STATUS <job_id>\n`
- Response:
  - `STATE <job_id> QUEUED\n`                  -> Client prints `<job_id> QUEUED`, exits 0.
  - `STATE <job_id> RUNNING\n`                 -> Client prints `<job_id> RUNNING`, exits 0.
  - `STATE <job_id> DONE <exit_code>\n`        -> Client prints `<job_id> DONE <exit_code>`, exits 0.
  - `STATE <job_id> KILLED TIMEOUT\n`          -> Client prints `<job_id> KILLED TIMEOUT`, exits 0.
  - `STATE <job_id> KILLED SIGNAL <sig_num>\n` -> Client prints `<job_id> KILLED SIGNAL <sig_num>`, exits 0.
  - `STATE <job_id> CANCELLED\n`               -> Client prints `<job_id> CANCELLED`, exits 0.
  - `ERR <job_id> UNKNOWN\n`                   -> Client prints `<job_id> UNKNOWN` to stdout, exits 2.

### 2.3 CANCEL
- Request:  `CLIENT CANCEL <job_id>\n`
- Response:
  - `OK <job_id> CANCELLED\n`          -> Client prints `<job_id> CANCELLED` to stdout, exits 0.
  - `ERR <job_id> ALREADY FINISHED\n`  -> Client prints `<job_id> ALREADY FINISHED` to stdout, exits 1.
  - `ERR <job_id> UNKNOWN\n`           -> Client prints `<job_id> UNKNOWN` to stdout, exits 2.

### 2.4 FETCH
- Request:  `CLIENT FETCH <job_id>\n`
- Response:
  - `OK <byte_length>\n<raw_bytes>`    -> Client writes `<raw_bytes>` to stdout byte-for-byte, exits 0.
  - `ERR <job_id> NOT FINISHED\n`      -> Client prints `<job_id> NOT FINISHED` to stderr (nothing on stdout), exits 1.
  - `ERR <job_id> UNKNOWN\n`           -> Client prints `<job_id> UNKNOWN` to stdout, exits 2.

## 3. Worker <-> Server Messages (for Worker & Scheduler owners)
- Worker Handshake (on connect): `WORKER HELLO <K>\n`
- Server Dispatch Job:           `JOB RUN <job_id> <timeout_sec> <command_string>\n`
- Server Cancel Running Job:     `JOB CANCEL <job_id>\n`
- Worker Report Completion:
  - Header: `WORKER REPORT <job_id> <status_string> <output_byte_length>\n`
    (where `<status_string>` is `DONE:<code>`, `KILLED:TIMEOUT`, `KILLED:SIGNAL:<sig>`, or `CANCELLED`)
  - Body:   `<output_byte_length>` raw bytes of captured stdout+stderr.

## Scheduling 

New jobs enter Q0. At the end of a time slice the server lowers the job
one level (Q0, Q1, Q2), rotates within Q2, and gives the highest eligible
queue the next turn in FIFO order.

| Level | Time slice |
| --- | --- |
| Q0 | 3250 ms |
| Q1 | 6500 ms |
| Q2 | 13000 ms |

The first slice leaves room for a three-second job in row 6. The server
checks every 50 ms. It uses elapsed time because the child runs on a remote
machine. The optional client priority is stored but does not set a level.
A paused job gets boosted to Q0 after 15 seconds of waiting with its old FIFO ticket.
If nobody else is waiting, the current job continues at its new level.

Each job has a level and a ticket in the job table. Scanning for the lowest
level and then the smallest ticket avoids three extra copies of each job.
A worker can hold up to 128 children, with at most K active. When full it
can still resume its own stopped children. A newly connected worker cannot
resume someone else's process.

| Sender | Message | Effect |
| --- | --- | --- |
| Server | `JOB PAUSE <id>` | Worker sends SIGSTOP to the process group. |
| Worker | `WORKER PAUSED <id>` | waitpid observed a stop. The server frees one active slot. |
| Server | `JOB RESUME <id>` | Worker sends SIGCONT. The original job eventually sends its normal report. |

A job that exits during a pause request can report completion directly.
The server counts that slot once. A stopped job still reports RUNNING,
keeps its pipe and original wall-clock timeout, and can be cancelled.
After a lost worker or server restart, unfinished work starts over in Q0.
Upgrade the server and worker together.

Run `make && bash tests/mlfq.sh`. The test checks the stopped shell with ps,
checks its public status, fetches both halves of its output and cancels a
second stopped job. Here are consecutive scheduling events from a K=1 run,
with client connection lines omitted.

```
server: run T9-1 worker=0 Q0 slice=3250ms
server: paused T9-1 worker=0 -> Q1
server: run T9-2 worker=0 Q0 slice=3250ms
server: job finished T9-2 DONE 0
server: resume T9-1 worker=0 Q1 slice=6500ms
server: job finished T9-1 DONE 0
```

## Durability and recovery

The server appends each submission or state change to `jobs.log` using the
provided journal helper before updating the job table or replying to a client.
It keeps the journal write and table update under the same mutex. Finished
output is written to a temporary file, synced, renamed to `out/<id>` and
the directory is synced before completion is recorded.

At startup the server replays complete journal records, skips malformed
records, preserves final states and returns interrupted jobs to QUEUED.
Requeued jobs go to the end of Q0. Job IDs continue from the last submission.
A crash can cause a command to execute again, so commands with side effects
need their own protection against repeated execution.

Run the checks from the repository root with the test ports free.

```sh
make
bash tests/contract.sh
bash tests/mlfq.sh
bash tests/recovery.sh
bash tests/restart_test.sh
```

The recovery and restart tests use temporary working directories. Keep
`jobs.log`, `out/` and the compiled programs out of Git. See `report.pdf`
for the design, scheduling trace, recovery evidence and component owners.
