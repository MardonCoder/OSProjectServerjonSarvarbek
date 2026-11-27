/* server.c - the job runner's server
 *
 *   ./server <port>
 *
 * One thread per connection, one mutex (lock) for the job table and the worker table.
 * The first line on a connection says who is calling (messages: README.md sections 2 and 3):
 *   CLIENT ...         one request, one answer, then close       -> serve_client()
 *   WORKER HELLO <K>   stays open until the worker leaves        -> serve_worker()
 * Nothing slow (a socket read, an answer to a client) happens while the lock is held,
 * so a silent client or a dead worker never stops the others.
 *
 * Durability (Details 2): every change of a job is first written to jobs.log, then made.
 * At start the server replays jobs.log, so no job that got an id is lost by kill -9.
 * The output of job T9-7 is kept in the file out/T9-7.
 */
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <sys/stat.h>
#include "protocol.h"
#include "journal.h"

#define TEAM_NUMBER "T9"
#define MAX_JOBS    10000   /* shortcut: fixed table, T9-1..T9-10000 in total; grow it if a team needs more */
#define MAX_WORKERS 32

struct job {                /* jobs[i] is job T9-(i+1) */
    char state[32];         /* QUEUED, RUNNING, DONE 3, KILLED TIMEOUT, KILLED SIGNAL 9, CANCELLED */
    int timeout, priority;
    char *cmd;
    int worker;             /* index in workers[] while a worker holds the job, else -1 */
};

struct worker {
    int fd;
    int k;                  /* its K; 0 = this entry is free */
    int busy;               /* jobs sent to it and not reported yet; free slots = k - busy */
};

static struct job jobs[MAX_JOBS];
static int njobs = 0;
static struct worker workers[MAX_WORKERS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int listen_fd = -1;
static int journal_fd = -1;

/* ---- Job table and journal ----
 * jobs.log has two kinds of line, one per change, in the order of the changes:
 *   SUBMIT T9-7 <timeout> <priority> <command>
 *   STATE T9-7 <state>                              e.g. STATE T9-7 DONE 0
 */

static int job_num(const struct job *j) { return (int)(j - jobs) + 1; }

/* Change the table as one journal line says. It never writes to the journal, so the replay
   at start can call it alone. A line it does not understand is skipped. */
static void apply(const char *line) {
    int n, timeout, prio, off = 0;
    if (sscanf(line, "SUBMIT " TEAM_NUMBER "-%d %d %d %n", &n, &timeout, &prio, &off) == 3 && off > 0
        && n == njobs + 1 && n <= MAX_JOBS) {
        struct job *j = &jobs[njobs++];
        j->timeout = timeout;
        j->priority = prio;
        j->cmd = strdup(line + off);
        j->worker = -1;
        snprintf(j->state, sizeof j->state, "QUEUED");
    } else if (sscanf(line, "STATE " TEAM_NUMBER "-%d %n", &n, &off) == 1 && off > 0 && line[off] != '\0'
               && n >= 1 && n <= njobs) {
        snprintf(jobs[n - 1].state, sizeof jobs[n - 1].state, "%s", line + off);
    }
}

/* Every change goes through here: first the line into jobs.log (journal_append returns only
   when it is on the disk), then the same line into the table. Called with the lock held, so
   the order of the lines in the file is the order of the changes. */
static void record(const char *line) {
    if (journal_append(journal_fd, line) < 0) {
        /* "on the disk before the answer" cannot be kept: stop rather than answer without it */
        fprintf(stderr, "server: cannot write jobs.log, stopping\n");
        exit(1);
    }
    apply(line);
}

static void set_state(struct job *j, const char *state) {
    char line[64];
    snprintf(line, sizeof line, "STATE %s-%d %s", TEAM_NUMBER, job_num(j), state);
    record(line);
}

static int finished(const struct job *j) {
    return strcmp(j->state, "QUEUED") != 0 && strcmp(j->state, "RUNNING") != 0;
}

/* "T9-7" -> &jobs[6]; NULL for an id this server never issued */
static struct job *find_job(const char *id) {
    int n;
    char extra;
    if (sscanf(id, TEAM_NUMBER "-%d%c", &n, &extra) == 1 && n >= 1 && n <= njobs)
        return &jobs[n - 1];
    return NULL;
}

/* Write the output to out/T9-7 and wait until it is on the disk. Called before the job is
   journalled as finished, so a finished job in jobs.log always has its output file. */
static void save_output(const struct job *j, const char *out, size_t len) {
    char path[64];
    snprintf(path, sizeof path, "out/%s-%d", TEAM_NUMBER, job_num(j));
    FILE *f = fopen(path, "wb");
    if (f == NULL || fwrite(out, 1, len, f) != len || fflush(f) != 0 || fsync(fileno(f)) != 0)
        fprintf(stderr, "server: could not save %s\n", path);
    if (f != NULL) fclose(f);
}

/* ---- Scheduler ---- */

/* The policy: FIFO, the QUEUED job with the smallest id. A job given back by a dead
   worker keeps its id, so it runs before newer jobs. */
static struct job *pick_next(void) {
    for (int i = 0; i < njobs; i++)
        if (strcmp(jobs[i].state, "QUEUED") == 0) return &jobs[i];
    return NULL;
}

/* Fill every free worker slot. Call with the lock held. */
static void dispatch(void) {
    for (int w = 0; w < MAX_WORKERS; w++)
        while (workers[w].k > 0 && workers[w].busy < workers[w].k) {
            struct job *j = pick_next();
            if (j == NULL) return;
            char line[MAX_LINE_LEN + 64];
            int n = snprintf(line, sizeof line, "JOB RUN %s-%d %d %s\n", TEAM_NUMBER, job_num(j), j->timeout, j->cmd);
            set_state(j, "RUNNING");
            j->worker = w;
            workers[w].busy++;
            /* a failed write needs nothing here: the worker's thread sees the dead socket and requeues */
            proto_write_all(workers[w].fd, line, (size_t)n);
            printf("server: job sent %s-%d to worker %d\n", TEAM_NUMBER, job_num(j), w);
        }
}

/* ---- Workers ---- */

static void serve_worker(int fd, int k) {
    pthread_mutex_lock(&lock);
    int w = 0;
    while (w < MAX_WORKERS && workers[w].k > 0) w++;
    if (w == MAX_WORKERS) {
        pthread_mutex_unlock(&lock);
        fprintf(stderr, "server: too many workers, refusing one\n");
        return;
    }
    workers[w] = (struct worker){ .fd = fd, .k = k, .busy = 0 };
    printf("server: worker %d connected, K=%d\n", w, k);
    dispatch();
    pthread_mutex_unlock(&lock);

    /* Read reports until read() gives EOF or an error, or a frame is cut: the worker is gone. */
    char line[MAX_LINE_LEN], id[64], status[32];
    size_t len;
    while (proto_read_line(fd, line, sizeof line) >= 0
           && sscanf(line, "WORKER REPORT %63s %31s %zu", id, status, &len) == 3
           && len <= MAX_OUTPUT_LEN) {
        char *out = malloc(len + 1);
        if (out == NULL || proto_read_exact(fd, out, len) < 0) {   /* body cut off */
            free(out);
            break;
        }
        for (char *c = status; *c; c++)
            if (*c == ':') *c = ' ';                /* DONE:3 -> DONE 3, the way status prints it */

        pthread_mutex_lock(&lock);
        struct job *j = find_job(id);
        if (j != NULL && j->worker == w) {
            j->worker = -1;
            workers[w].busy--;                      /* the slot is free again */
            save_output(j, out, len);               /* the output file first, then the journal line */
            if (!finished(j)) set_state(j, status); /* a job cancelled meanwhile stays CANCELLED */
            printf("server: job finished %s %s\n", id, j->state);
            dispatch();
        }
        pthread_mutex_unlock(&lock);
        free(out);
    }

    /* The worker is gone. After SIGTERM it sent every report before closing, so those are
       already in the table. If it vanished (kill -9, network), its running jobs go back to
       QUEUED and run again from the start on another worker. */
    pthread_mutex_lock(&lock);
    int back = 0;
    for (int i = 0; i < njobs; i++)
        if (jobs[i].worker == w) {
            jobs[i].worker = -1;
            if (!finished(&jobs[i])) {
                set_state(&jobs[i], "QUEUED");
                back++;
            }
        }
    workers[w].k = 0;                               /* its slots are gone */
    printf("server: worker %d disconnected, %d job(s) back to QUEUED\n", w, back);
    dispatch();
    pthread_mutex_unlock(&lock);
}

/* ---- Clients ---- */

static void serve_client(int fd, const char *line) {
    char verb[16], id[64], head[MAX_LINE_LEN];
    char *body = NULL;
    size_t blen = 0;
    int timeout, prio, off = 0, n = 0;

    pthread_mutex_lock(&lock);
    if (sscanf(line, "CLIENT SUBMIT %d %d %n", &timeout, &prio, &off) == 2 && off > 0) {
        char rec[MAX_LINE_LEN + 64];
        int len = snprintf(rec, sizeof rec, "SUBMIT %s-%d %d %d %s", TEAM_NUMBER, njobs + 1, timeout, prio, line + off);
        if (njobs == MAX_JOBS || len > JOURNAL_LINE - 1) {   /* journal_append would refuse it */
            fprintf(stderr, "server: job refused (table full or command too long)\n");
        } else {
            record(rec);                            /* on the disk before the id is sent */
            n = snprintf(head, sizeof head, "ID %s-%d\n", TEAM_NUMBER, njobs);
            printf("server: job accepted %s-%d: %s\n", TEAM_NUMBER, njobs, jobs[njobs - 1].cmd);
            dispatch();
        }
    } else if (sscanf(line, "CLIENT %15s %63s", verb, id) == 2) {
        struct job *j = find_job(id);
        if (j == NULL) {
            n = snprintf(head, sizeof head, "ERR %s UNKNOWN\n", id);
        } else if (strcmp(verb, "STATUS") == 0) {
            n = snprintf(head, sizeof head, "STATE %s %s\n", id, j->state);
        } else if (strcmp(verb, "CANCEL") == 0 && finished(j)) {
            n = snprintf(head, sizeof head, "ERR %s ALREADY FINISHED\n", id);
        } else if (strcmp(verb, "CANCEL") == 0) {
            set_state(j, "CANCELLED");              /* on the disk before anyone hears of it */
            if (j->worker >= 0) {   /* running: only its worker can kill it; the slot frees when the report comes */
                n = snprintf(head, sizeof head, "JOB CANCEL %s-%d\n", TEAM_NUMBER, job_num(j));
                proto_write_all(workers[j->worker].fd, head, (size_t)n);
            }
            printf("server: job cancelled %s\n", id);
            n = snprintf(head, sizeof head, "OK %s CANCELLED\n", id);
        } else if (strcmp(verb, "FETCH") == 0 && !finished(j)) {
            n = snprintf(head, sizeof head, "ERR %s NOT FINISHED\n", id);
        } else if (strcmp(verb, "FETCH") == 0) {
            char path[64];
            snprintf(path, sizeof path, "out/%s-%d", TEAM_NUMBER, job_num(j));
            FILE *f = fopen(path, "rb");            /* no file: finished without output (cancelled while QUEUED) */
            body = malloc(MAX_OUTPUT_LEN);
            if (f != NULL && body != NULL) blen = fread(body, 1, MAX_OUTPUT_LEN, f);
            if (f != NULL) fclose(f);
            n = snprintf(head, sizeof head, "OK %zu\n", blen);
        }
    }
    pthread_mutex_unlock(&lock);

    /* Answer outside the lock: a client that never reads must not stop the others. */
    if (n > 0 && proto_write_all(fd, head, (size_t)n) == 0 && blen > 0)
        proto_write_all(fd, body, blen);
    free(body);
}

/* One thread per connection. */
static void *serve(void *arg) {
    int fd = (int)(intptr_t)arg, k;
    char line[MAX_LINE_LEN];
    int r = proto_read_line(fd, line, sizeof line);
    if (r == -2)
        fprintf(stderr, "server: client died mid-request, dropping frame\n");
    if (r >= 0 && sscanf(line, "WORKER HELLO %d", &k) == 1 && k >= 1) {
        serve_worker(fd, k);
    } else if (r >= 0) {
        printf("server: client connected\n");
        serve_client(fd, line);
    }
    close(fd);
    return NULL;
}

/* Only async-signal-safe calls in here: write, close, _exit. */
static void on_term(int sig) {
    (void)sig;
    static const char msg[] = "server: shutting down\n";
    write(STDOUT_FILENO, msg, sizeof msg - 1);
    close(listen_fd);
    _exit(0);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <port>\n", argv[0]);
        return 1;
    }
    int port = atoi(argv[1]);

    setvbuf(stdout, NULL, _IOLBF, 0);   /* one log line at a time, even into a file */
    signal(SIGPIPE, SIG_IGN);           /* writing to a dead worker or client gives an error, not a kill */

    /* Restart: rebuild the table from jobs.log before anyone can connect. */
    mkdir("out", 0755);                     /* job outputs; already there after a restart */
    journal_fd = journal_open("jobs.log");  /* also cuts off a half-written last line */
    if (journal_fd < 0) {
        perror("server: jobs.log");
        return 1;
    }
    int rd = journal_read_open("jobs.log");
    if (rd >= 0) {
        char line[JOURNAL_LINE];
        while (journal_next(rd, line, sizeof line) == 1)
            apply(line);                    /* apply alone: the replay must not write the lines again */
        journal_read_close(rd);
    }
    int back = 0;                           /* RUNNING on a worker of the dead server: run again from the start */
    for (int i = 0; i < njobs; i++)
        if (strcmp(jobs[i].state, "RUNNING") == 0) {
            set_state(&jobs[i], "QUEUED");
            back++;
        }

    listen_fd = server_listen(port);    /* net.h; SO_REUSEADDR, so a restart binds at once */
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    printf("server: listening on port %d\n", port);
    printf("server: jobs.log replayed, %d job(s), %d back to QUEUED\n", njobs, back);

    for (;;) {
        /* accept() directly, not net.h's server_accept(): one failed accept must not end the server */
        int c = accept(listen_fd, NULL, NULL);
        if (c < 0) {
            perror("server: accept");
            continue;
        }
        pthread_t t;
        if (pthread_create(&t, NULL, serve, (void *)(intptr_t)c) != 0) {
            close(c);
            continue;
        }
        pthread_detach(t);
    }
}
