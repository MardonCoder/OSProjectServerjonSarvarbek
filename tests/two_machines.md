# Two-machine run (upload checklist item 7)

The server runs on machine A and the worker on machine B. A and B are two laptops
on the same Wi-Fi, or two virtual machines with **bridged** networking (each VM gets
its own address on the real network). The client runs on machine A. Between the
two machines, never use 127.0.0.1: that address always means "this machine".

Do this once before the upload, and again at the fair. Save everything marked
**SAVE**: it goes into report section 5.

## 0. Build on both machines

On A and on B, in a clone of the repository:

```sh
make
ls server worker client
```

## 1. Find the addresses

On each machine:

```sh
ip a
```

Ignore `lo` (that is 127.0.0.1). Under the other interface (often `enp0s3`,
`eth0` or `wlan0`) the line `inet 192.168.1.23/24` gives the address
`192.168.1.23`. Below, `A_IP` is machine A's address.

**SAVE:** the `inet` line of A and the `inet` line of B.

Check that B can reach A: on B run `ping -c 2 A_IP`. If it fails, the machines
are not on the same network (for a VM: switch its network to "Bridged Adapter").

## 2. Start the server on A, the worker on B

Machine A, terminal 1:

```sh
rm -f jobs.log; rm -rf out
./server 5000 2>&1 | tee server.log
```

Machine B:

```sh
./worker A_IP 5000 1 | tee worker.log
```

Expected first lines: `server: listening on port 5000` on A and
`worker: connected to A_IP:5000, K=1` on B. The server also prints
`server: worker 0 connected, K=1`.

## 3. Submit, status and fetch from A

Machine A, terminal 2:

```sh
./client A_IP 5000 submit "hostname" 10
./client A_IP 5000 status T9-1
./client A_IP 5000 fetch T9-1
```

Expected: `T9-1`, then `T9-1 DONE 0`, then **B's host name**. The output comes
from machine B, so this proves the job ran on the other machine.

**SAVE:** these three commands and their output.

## 4. The fair demo: kill -9 on the server while a job runs

Machine A, terminal 2:

```sh
./client A_IP 5000 submit "sleep 20; echo survived" 60
./client A_IP 5000 status T9-2
```

Expected: `T9-2`, then `T9-2 RUNNING`. Now kill the server with signal 9
(SIGKILL: it cannot be caught, so the server gets no chance to clean up):

```sh
pkill -9 -x server
```

On B the worker prints `worker: lost the server connection`, kills its job and
exits by itself. Restart both, server first:

Machine A, terminal 1:

```sh
./server 5000 2>&1 | tee server2.log
```

Machine B:

```sh
./worker A_IP 5000 1 | tee worker2.log
```

The server's second line is `server: jobs.log replayed, 2 job(s), 1 back to QUEUED`:
T9-1 kept its result, and T9-2 was RUNNING, so it goes back to QUEUED and runs
again from the start. Wait 20 seconds, then on A, terminal 2:

```sh
./client A_IP 5000 status T9-1
./client A_IP 5000 fetch T9-1
./client A_IP 5000 status T9-2
./client A_IP 5000 fetch T9-2
./client A_IP 5000 submit "echo d" 10
```

Expected: `T9-1 DONE 0`, B's host name, `T9-2 DONE 0`, `survived`, `T9-3`.

**SAVE:** these client lines, `server.log`, `server2.log`, `worker.log`,
`worker2.log` and `cat jobs.log`.

## 5. Stop

Ctrl-C on the worker, then Ctrl-C on the server (both handle SIGINT the same
way as SIGTERM). Then fill the placeholder in report section 5 with the saved
lines and rebuild report.pdf (see the top of `report.html`).
