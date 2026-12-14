/* worker.c - Worker and limits (owner: Jabbarov Iskander)
 *
 *   ./worker <server-host> <server-port> [K]
 *
 * Talks to the server with the messages of README.md section 3:
 *   worker -> server   WORKER HELLO <K>                         (first message)
 *   server -> worker   JOB RUN <id> <timeout_sec> <command>     -> run_job()
 *   server -> worker   JOB CANCEL <id>                          -> cancel_job()
 *   worker -> server   WORKER REPORT <id> <status> <len>\n + <len> raw bytes of output
 *                      status: DONE:<code> | KILLED:TIMEOUT | KILLED:SIGNAL:<sig> | CANCELLED
 *
 * One thread and one poll() loop. poll() watches the server socket and the output pipe
 * of every running job, and wakes at least every 100 ms so the loop can kill jobs whose
 * time is up and reap children that have exited.
 */
#define _GNU_SOURCE                 /* for pipe2() */
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <sys/wait.h>
#include "protocol.h"

enum { ACTIVE, STOPPING, PAUSED };

/* Why WE killed a job. waitpid() only says "killed by signal 9"; it cannot tell
   a timeout from a cancel from a kill by somebody else, so the worker remembers. */
enum { WHY_NONE, WHY_TIMEOUT, WHY_CANCEL };

struct job {
    int used, mode;
    char id[64];
    pid_t pid;                      /* the job's shell; also its process group id */
    int out_fd;                     /* read end of the output pipe, -1 once closed */
    long long deadline;             /* in ms on the monotonic clock */
    int why;
    size_t len;                     /* bytes kept in out[] */
    char out[MAX_OUTPUT_LEN];       /* first 64 KiB of stdout+stderr; the rest is dropped */
};

static struct job jobs[MAX_RESIDENT];
static int K = 1;
static int server_fd = -1;
static volatile sig_atomic_t stop = 0;

static void on_term(int sig) { (void)sig; stop = 1; }

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void send_report(const char *id, const char *status, const char *out, size_t len) {
    char head[MAX_LINE_LEN];
    int n = snprintf(head, sizeof head, "WORKER REPORT %s %s %zu\n", id, status, len);
    if (proto_write_all(server_fd, head, (size_t)n) < 0 || proto_write_all(server_fd, out, len) < 0)
        fprintf(stderr, "worker: could not send the report of %s\n", id);
    printf("worker: %s finished %s (%zu bytes of output)\n", id, status, len);
}

/* Read everything the job has written so far. Keep the first MAX_OUTPUT_LEN bytes and
   drop the rest, but never stop reading: a job blocked on a full pipe would never end. */
static void drain(struct job *j) {
    char buf[4096];
    while (j->out_fd >= 0) {
        ssize_t n = read(j->out_fd, buf, sizeof buf);
        if (n > 0) {
            size_t keep = MAX_OUTPUT_LEN - j->len;
            if ((size_t)n < keep) keep = (size_t)n;
            memcpy(j->out + j->len, buf, keep);
            j->len += keep;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && errno == EAGAIN) {
            return;                 /* nothing more for now */
        } else {                    /* 0 = EOF, every writer has closed (or a read error) */
            close(j->out_fd);
            j->out_fd = -1;
        }
    }
}

static int active_count(void) {
    int count = 0;
    for (int i = 0; i < MAX_RESIDENT; i++)
        if (jobs[i].used && jobs[i].mode != PAUSED) count++;
    return count;
}

/* The only function that calls fork(). */
static void run_job(const char *id, int timeout, const char *cmd) {
    struct job *j = NULL;
    for (int i = 0; i < MAX_RESIDENT && j == NULL; i++)
        if (!jobs[i].used) j = &jobs[i];

    int p[2];
    pid_t pid = -1;
    if (j != NULL && active_count() < K && pipe2(p, O_CLOEXEC) == 0) {   /* CLOEXEC: other jobs never inherit this pipe */
        pid = fork();
        if (pid < 0) { close(p[0]); close(p[1]); }
    }
    if (pid < 0) {
        /* No free slot (the server sent more than K) or no pipe/fork. The protocol has no
           "reject", so answer the way sh answers a command it cannot start: exit code 127. */
        const char *msg = "worker: cannot start the job\n";
        fprintf(stderr, "worker: cannot start %s (%s)\n", id, j ? strerror(errno) : "no free slot");
        send_report(id, "DONE:127", msg, strlen(msg));
        return;
    }

    if (pid == 0) {                             /* child: becomes the job */
        setpgid(0, 0);                          /* own process group: kill(-pid) reaches all it starts */
        signal(SIGPIPE, SIG_DFL);               /* the worker ignores SIGPIPE, and exec keeps "ignored" */
        int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
        dup2(devnull, 0);                       /* a job must not read the worker's terminal */
        dup2(p[1], 1);                          /* stdout and stderr into the same pipe, */
        dup2(p[1], 2);                          /* so the output keeps the order it was written in */
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }

    setpgid(pid, pid);              /* parent does it too: a cancel can come before the child runs */
    close(p[1]);                    /* parent keeps only the read end, or EOF would never come */
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    j->used = 1;
    j->mode = ACTIVE;
    snprintf(j->id, sizeof j->id, "%s", id);
    j->pid = pid;
    j->out_fd = p[0];
    j->deadline = now_ms() + timeout * 1000LL;
    j->why = WHY_NONE;
    j->len = 0;
    printf("worker: %s started, pid %d, timeout %d s: %s\n", id, (int)pid, timeout, cmd);
}

/* The job's shell has been reaped: build the honest status and report it. */
static void finish(struct job *j, int st) {
    kill(-j->pid, SIGKILL);         /* anything the job left behind (sleep 100 &) dies with it */
    drain(j);                       /* what the shell wrote just before exiting is still in the pipe */
    if (j->out_fd >= 0) { close(j->out_fd); j->out_fd = -1; }

    char status[32];
    if (WIFEXITED(st))              /* it really exited: report its own exit code */
        snprintf(status, sizeof status, "DONE:%d", WEXITSTATUS(st));
    else if (j->why == WHY_TIMEOUT) /* killed by our timer: KILLED TIMEOUT, never DONE 0 */
        snprintf(status, sizeof status, "KILLED:TIMEOUT");
    else if (j->why == WHY_CANCEL)  /* killed because the server sent JOB CANCEL */
        snprintf(status, sizeof status, "CANCELLED");
    else                            /* killed by somebody else, or by our SIGTERM shutdown (9) */
        snprintf(status, sizeof status, "KILLED:SIGNAL:%d", WTERMSIG(st));
    send_report(j->id, status, j->out, j->len);
    j->used = 0;
}

/* Zero zombies: collect every child that has exited, without blocking. */
static void reap(void) {
    int st;
    pid_t pid;
    while ((pid = waitpid(-1, &st, WNOHANG | WUNTRACED)) > 0)
        for (int i = 0; i < MAX_RESIDENT; i++) {
            struct job *j = &jobs[i];
            if (!j->used || j->pid != pid) continue;
            if (WIFSTOPPED(st)) {
                /* Only release the slot after the shell actually stopped. */
                if (j->mode == STOPPING) {
                    j->mode = PAUSED;
                    char msg[96];
                    int n = snprintf(msg, sizeof msg, "WORKER PAUSED %s\n", j->id);
                    if (proto_write_all(server_fd, msg, n) < 0) stop = 1;
                }
            } else {
                finish(j, st);
            }
            break;
        }
}

static void cancel_job(const char *id) {
    for (int i = 0; i < MAX_RESIDENT; i++)
        if (jobs[i].used && strcmp(jobs[i].id, id) == 0) {
            if (jobs[i].why == WHY_NONE) jobs[i].why = WHY_CANCEL;
            kill(-jobs[i].pid, SIGKILL);        /* minus: the whole process group */
            printf("worker: %s cancelled, killed group %d\n", id, (int)jobs[i].pid);
            return;
        }
    /* not running here: it already finished and its report is on the way */
}

/* The deadline stays on the wall clock, including time spent stopped. */
static void control_job(const char *id, int pause_job) {
    for (int i = 0; i < MAX_RESIDENT; i++) {
        struct job *j = &jobs[i];
        if (!j->used || strcmp(j->id, id) != 0 || j->why != WHY_NONE) continue;
        if (pause_job && j->mode == ACTIVE) {
            if (kill(-j->pid, SIGSTOP) == 0) j->mode = STOPPING;
        } else if (!pause_job && j->mode == PAUSED && active_count() < K) {
            if (kill(-j->pid, SIGCONT) == 0) j->mode = ACTIVE;
        }
        return;
    }
}

static void handle_line(char *line) {
    char id[64];
    int timeout, off = 0;
    if (sscanf(line, "JOB RUN %63s %d %n", id, &timeout, &off) == 2 && off > 0)
        run_job(id, timeout, line + off);       /* the command is the rest of the line */
    else if (sscanf(line, "JOB PAUSE %63s", id) == 1)
        control_job(id, 1);
    else if (sscanf(line, "JOB RESUME %63s", id) == 1)
        control_job(id, 0);
    else if (sscanf(line, "JOB CANCEL %63s", id) == 1)
        cancel_job(id);
    else
        fprintf(stderr, "worker: unknown message from server: %s\n", line);
}

int main(int argc, char **argv) {
    if (argc < 3 || argc > 4) {
        fprintf(stderr, "usage: %s <server-host> <server-port> [K]\n", argv[0]);
        return 1;
    }
    if (argc == 4) K = atoi(argv[3]);
    if (K < 1 || K > MAX_K) {
        fprintf(stderr, "worker: K must be between 1 and %d\n", MAX_K);
        return 1;
    }

    setvbuf(stdout, NULL, _IOLBF, 0);           /* one log line at a time, even into a file */
    signal(SIGPIPE, SIG_IGN);                   /* a dead server gives write() an error, not a kill */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;                    /* no SA_RESTART: poll() returns at once */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    server_fd = client_connect(argv[1], atoi(argv[2]));   /* net.h: prints the error and exits */
    fcntl(server_fd, F_SETFD, FD_CLOEXEC);      /* jobs must not inherit the server connection */
    char hello[64];
    int n = snprintf(hello, sizeof hello, "WORKER HELLO %d\n", K);
    if (proto_write_all(server_fd, hello, (size_t)n) < 0) {
        perror("worker: hello");
        return 1;
    }
    printf("worker: connected to %s:%s, K=%d\n", argv[1], argv[2], K);

    while (!stop) {
        struct pollfd pfd[MAX_RESIDENT + 1];
        struct job *who[MAX_RESIDENT + 1];
        int nfd = 0;
        pfd[nfd] = (struct pollfd){ .fd = server_fd, .events = POLLIN };
        who[nfd++] = NULL;
        for (int i = 0; i < MAX_RESIDENT; i++)
            if (jobs[i].used && jobs[i].out_fd >= 0) {
                pfd[nfd] = (struct pollfd){ .fd = jobs[i].out_fd, .events = POLLIN };
                who[nfd++] = &jobs[i];
            }

        int r = poll(pfd, nfd, 100);
        if (r < 0 && errno != EINTR) { perror("worker: poll"); break; }
        if (r > 0) {
            if (pfd[0].revents) {
                char line[MAX_LINE_LEN + 64];
                if (proto_read_line(server_fd, line, sizeof line) < 0) {
                    printf("worker: lost the server connection\n");
                    break;
                }
                handle_line(line);
            }
            for (int i = 1; i < nfd; i++)
                if (pfd[i].revents) drain(who[i]);
        }

        long long now = now_ms();
        for (int i = 0; i < MAX_RESIDENT; i++)
            if (jobs[i].used && jobs[i].why == WHY_NONE && now >= jobs[i].deadline) {
                jobs[i].why = WHY_TIMEOUT;      /* remember why, before the kill */
                kill(-jobs[i].pid, SIGKILL);    /* sh -c "sleep 100" is two processes: kill both */
                printf("worker: %s timed out, killed group %d\n", jobs[i].id, (int)jobs[i].pid);
            }
        reap();
    }

    /* SIGTERM, Ctrl-C or no server: kill every job, reap it, report it, exit.
       The reports are best effort: a server that does not read must not keep us here. */
    fcntl(server_fd, F_SETFL, O_NONBLOCK);
    for (int i = 0; i < MAX_RESIDENT; i++)
        if (jobs[i].used) {
            int st;
            kill(-jobs[i].pid, SIGKILL);
            while (waitpid(jobs[i].pid, &st, 0) < 0 && errno == EINTR) {}
            finish(&jobs[i], st);               /* why is WHY_NONE, so: KILLED:SIGNAL:9 */
        }
    close(server_fd);
    printf("worker: exiting\n");
    return 0;
}
