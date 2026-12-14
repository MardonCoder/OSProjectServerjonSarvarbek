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
#include <time.h>
#include <signal.h>
#include <stdint.h>
#include <limits.h>
#include <sys/stat.h>
#include "protocol.h"
#include "journal.h"

#define TEAM_NUMBER "T9"
#define MAX_JOBS    10000   /* shortcut: fixed table, T9-1..T9-10000 in total; grow it if a team needs more */
#define MAX_WORKERS 32

enum { READY, ACTIVE, STOPPING, PAUSED };
static long long ticket;

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

struct job {                /* jobs[i] is job T9-(i+1) */
    char state[32];         /* QUEUED, RUNNING, DONE 3, KILLED TIMEOUT, KILLED SIGNAL 9, CANCELLED */
    int timeout, priority;
    char *cmd;
    int level, mode;
    long long ticket, until, since;
    int worker;             /* index in workers[] while a worker holds the job, else -1 */
};

struct worker {
    int fd;
    int k;                  /* its K; 0 = this entry is free */
    int busy, resident;     /* resident includes stopped jobs */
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

/* Read one decimal number and its separator. Check the range before
   converting to int, so a damaged record cannot wrap to a valid id. */
static int read_number(const char **p, int min, int max, char sep, int *out) {
    char *end;
    if (**p < '0' || **p > '9') return 0;
    errno = 0;
    long n = strtol(*p, &end, 10);
    if (errno == ERANGE || n < min || n > max || *end != sep ||
        (end - *p > 1 && **p == '0')) return 0;
    *out = (int)n;
    *p = sep ? end + 1 : end;
    return 1;
}

/* Only the five public states belong in the table. */
static int valid_state(const char *state) {
    int n;
    if (!strcmp(state, "QUEUED") || !strcmp(state, "RUNNING") ||
        !strcmp(state, "CANCELLED") || !strcmp(state, "KILLED TIMEOUT"))
        return 1;
    if (!strncmp(state, "DONE ", 5)) {
        state += 5;
        return read_number(&state, 0, 255, '\0', &n);
    }
    if (!strncmp(state, "KILLED SIGNAL ", 14)) {
        state += 14;
        return read_number(&state, 1, NSIG - 1, '\0', &n);
    }
    return 0;
}

/* Change the table as one journal line says. It never writes to the journal, so the replay
   at start can call it alone. A line it does not understand is skipped. */
static int apply(const char *line) {
    int n, timeout, prio;
    const char *p = line;
    if (!strncmp(p, "SUBMIT " TEAM_NUMBER "-", sizeof("SUBMIT " TEAM_NUMBER "-") - 1)) {
        p += sizeof("SUBMIT " TEAM_NUMBER "-") - 1;
        if (!read_number(&p, 1, MAX_JOBS, ' ', &n) || n != njobs + 1 ||
            !read_number(&p, 1, INT_MAX, ' ', &timeout) ||
            !read_number(&p, 0, 9, ' ', &prio)) return 0;
        struct job *j = &jobs[njobs++];
        j->ticket = ++ticket;
        j->timeout = timeout;
        j->priority = prio;
        j->cmd = strdup(p);
        if (!j->cmd) { perror("server: strdup"); exit(1); }
        j->worker = -1;
        snprintf(j->state, sizeof j->state, "QUEUED");
        return 1;
    }
    if (!strncmp(p, "STATE " TEAM_NUMBER "-", sizeof("STATE " TEAM_NUMBER "-") - 1)) {
        p += sizeof("STATE " TEAM_NUMBER "-") - 1;
        if (!read_number(&p, 1, njobs, ' ', &n) || !valid_state(p)) return 0;
        struct job *j = &jobs[n - 1];
        /* A finished job never changes state again. */
        if (!strcmp(j->state, "QUEUED")) {
            if (strcmp(p, "RUNNING") && strcmp(p, "CANCELLED")) return 0;
        } else if (strcmp(j->state, "RUNNING") || !strcmp(p, "RUNNING")) {
            return 0;
        }
        snprintf(j->state, sizeof j->state, "%s", p);
        if (!strcmp(p, "QUEUED")) {
            j->mode = READY;
            j->level = 0;
            j->ticket = ++ticket;
        }
        return 1;
    }
    return 0;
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
    if (!apply(line)) {
        fprintf(stderr, "server: invalid journal update\n");
        exit(1);
    }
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
    if (strncmp(id, TEAM_NUMBER "-", sizeof(TEAM_NUMBER "-") - 1)) return NULL;
    id += sizeof(TEAM_NUMBER "-") - 1;
    if (read_number(&id, 1, njobs, '\0', &n)) return &jobs[n - 1];
    return NULL;
}

/* fsync the directory as well as the file: the new file name must reach the disk. */
static int sync_dir(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int result = fsync(fd);
    if (close(fd) < 0) return -1;
    return result;
}

/* Write the output to out/T9-7 and wait until it is on the disk. Called before the job is
   journalled as finished, so a finished job in jobs.log always has its output file. */
static void save_output(const struct job *j, const char *out, size_t len) {
    char path[64], temp[80];
    snprintf(path, sizeof path, "out/%s-%d", TEAM_NUMBER, job_num(j));
    snprintf(temp, sizeof temp, "%s.tmp", path);
    FILE *f = fopen(temp, "wb");
    int ok = f && fwrite(out, 1, len, f) == len && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (f && fclose(f) != 0) ok = 0;
    /* A crash during a late cancellation report must leave the old file intact. */
    if (!ok || rename(temp, path) != 0 || sync_dir("out") != 0) {
        fprintf(stderr, "server: could not save %s, stopping before final state\n", path);
        exit(1);
    }
}

/* ---- Scheduler ---- */

/* Three logical FIFO queues. A ticket is a position at the tail.
   Paused jobs can only be picked by the worker that owns their PID. */
static const int quantum[] = {3250, 6500, 13000};

static struct job *pick_next(int w) {
    struct job *best = NULL;
    for (int i = 0; i < njobs; i++) {
        struct job *j = &jobs[i];
        if (j->mode == PAUSED && j->worker == w && !finished(j)) {
            /* eligible here */
        } else if (strcmp(j->state, "QUEUED") != 0 || workers[w].resident >= MAX_RESIDENT) {
            continue;
        }
        if (!best || j->level < best->level ||
            (j->level == best->level && j->ticket < best->ticket))
            best = j;
    }
    return best;
}

static void send_job(int w, const char *line) {
    if (proto_write_all(workers[w].fd, line, strlen(line)) < 0)
        shutdown(workers[w].fd, SHUT_RDWR);  /* wake the disconnect handler */
}

/* Called under lock. A stopped job resumes without another fork or journal entry. */
static void dispatch(void) {
    for (int w = 0; w < MAX_WORKERS; w++)
        while (workers[w].busy < workers[w].k) {
            struct job *j = pick_next(w);
            if (!j) break;
            char line[MAX_LINE_LEN + 64];
            int resume = j->mode == PAUSED;
            if (resume) {
                snprintf(line, sizeof line, "JOB RESUME %s-%d\n", TEAM_NUMBER, job_num(j));
            } else {
                snprintf(line, sizeof line, "JOB RUN %s-%d %d %s\n", TEAM_NUMBER, job_num(j), j->timeout, j->cmd);
                set_state(j, "RUNNING");
                j->worker = w;
                workers[w].resident++;
            }
            j->mode = ACTIVE;
            j->until = now_ms() + quantum[j->level];
            workers[w].busy++;
            send_job(w, line);
            printf("server: %s %s-%d worker=%d Q%d slice=%dms\n",
                   resume ? "resume" : "run", TEAM_NUMBER, job_num(j), w, j->level, quantum[j->level]);
        }
}

/* The timer must run even when no client sends a request. */
static void *scheduler(void *unused) {
    (void)unused;
    for (;;) {
        usleep(50000);
        pthread_mutex_lock(&lock);
        long long now = now_ms();
        for (int i = 0; i < njobs; i++) {
            struct job *j = &jobs[i];
            if (j->worker < 0 || finished(j)) continue;
            if (j->mode == PAUSED && now - j->since >= 15000 && j->level > 0) {
                j->level = 0;    /* keep the old ticket to beat later arrivals */
                printf("server: boost %s-%d Q0\n", TEAM_NUMBER, job_num(j));
            }
            if (j->mode != ACTIVE || now < j->until) continue;
            if (j->level < 2) j->level++;
            if (!pick_next(j->worker)) {
                j->until = now + quantum[j->level];  /* no competition */
                continue;
            }
            char line[96];
            snprintf(line, sizeof line, "JOB PAUSE %s-%d\n", TEAM_NUMBER, job_num(j));
            j->mode = STOPPING;
            send_job(j->worker, line);
        }
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

static void paused(int w, const char *id) {
    struct job *j = find_job(id);
    if (!j || j->worker != w || j->mode != STOPPING) return;
    j->mode = PAUSED;
    j->ticket = ++ticket;
    j->since = now_ms();
    workers[w].busy--;
    printf("server: paused %s worker=%d -> Q%d\n", id, w, j->level);
    dispatch();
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
    while (proto_read_line(fd, line, sizeof line) >= 0) {
        if (sscanf(line, "WORKER PAUSED %63s", id) == 1) {
            pthread_mutex_lock(&lock);
            paused(w, id);
            pthread_mutex_unlock(&lock);
            continue;
        }
        if (sscanf(line, "WORKER REPORT %63s %31s %zu", id, status, &len) != 3 ||
            len > MAX_OUTPUT_LEN) break;
        char *out = malloc(len + 1);
        if (out == NULL || proto_read_exact(fd, out, len) < 0) {   /* body cut off */
            free(out);
            break;
        }
        for (char *c = status; *c; c++)
            if (*c == ':') *c = ' ';                /* DONE:3 -> DONE 3, the way status prints it */

        if (!valid_state(status) || !strcmp(status, "QUEUED") || !strcmp(status, "RUNNING")) {
            free(out);
            break;
        }

        pthread_mutex_lock(&lock);
        struct job *j = find_job(id);
        if (j != NULL && j->worker == w) {
            j->worker = -1;
            if (j->mode != PAUSED) workers[w].busy--;
            workers[w].resident--;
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
    int timeout, prio, n = 0;

    pthread_mutex_lock(&lock);
    if (!strncmp(line, "CLIENT SUBMIT ", 14)) {
        const char *cmd = line + 14;
        if (!read_number(&cmd, 1, INT_MAX, ' ', &timeout) ||
            !read_number(&cmd, 0, 9, ' ', &prio)) {
            fprintf(stderr, "server: invalid submit\n");
            pthread_mutex_unlock(&lock);
            return;
        }
        char rec[MAX_LINE_LEN + 64];
        int len = snprintf(rec, sizeof rec, "SUBMIT %s-%d %d %d %s", TEAM_NUMBER, njobs + 1, timeout, prio, cmd);
        if (njobs == MAX_JOBS || len < 0 || len > JOURNAL_LINE - 1) {   /* journal_append would refuse it */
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
            /* There may be no report (queued job, lost worker or crash).
               Publish empty output first. A later report replaces it as a unit. */
            save_output(j, "", 0);
            set_state(j, "CANCELLED");              /* on the disk before anyone hears of it */
            if (j->worker >= 0) {   /* running: only its worker can kill it; the slot frees when the report comes */
                n = snprintf(head, sizeof head, "JOB CANCEL %s-%d\n", TEAM_NUMBER, job_num(j));
                send_job(j->worker, head);
            }
            printf("server: job cancelled %s\n", id);
            n = snprintf(head, sizeof head, "OK %s CANCELLED\n", id);
        } else if (strcmp(verb, "FETCH") == 0 && !finished(j)) {
            n = snprintf(head, sizeof head, "ERR %s NOT FINISHED\n", id);
        } else if (strcmp(verb, "FETCH") == 0) {
            char path[64];
            snprintf(path, sizeof path, "out/%s-%d", TEAM_NUMBER, job_num(j));
            FILE *f = fopen(path, "rb");
            /* Older logs can have a queued cancellation with no file. */
            if (!f && (errno != ENOENT || strcmp(j->state, "CANCELLED"))) {
                perror(path);
                pthread_mutex_unlock(&lock);
                return;
            }
            if (f) {
                body = malloc(MAX_OUTPUT_LEN);
                if (body) blen = fread(body, 1, MAX_OUTPUT_LEN, f);
                int failed = !body || ferror(f);
                fclose(f);
                if (failed) {
                    free(body);
                    pthread_mutex_unlock(&lock);
                    return;
                }
            }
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
    if (r >= 0 && sscanf(line, "WORKER HELLO %d", &k) == 1 && k >= 1 && k <= MAX_K) {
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
    struct stat dir;
    if ((mkdir("out", 0755) < 0 && errno != EEXIST) ||
        stat("out", &dir) < 0 || !S_ISDIR(dir.st_mode)) {
        fprintf(stderr, "server: cannot use out/ for job output\n");
        return 1;
    }
    journal_fd = journal_open("jobs.log");  /* also cuts off a half-written last line */
    if (journal_fd < 0) {
        perror("server: jobs.log");
        return 1;
    }
    /* Save the directory entries for jobs.log and out/ before accepting jobs. */
    if (sync_dir(".") != 0) {
        fprintf(stderr, "server: cannot sync working directory\n");
        return 1;
    }
    int rd = journal_read_open("jobs.log");
    if (rd < 0) { perror("server: replay"); return 1; }
    {
        char line[JOURNAL_LINE];
        off_t before = 0;
        while (journal_next(rd, line, sizeof line) == 1) {
            off_t after = lseek(rd, 0, SEEK_CUR);
            if (after < 0) { perror("server: replay"); return 1; }
            /* journal_next cuts long lines. Reject these and lines containing NUL. */
            if (after - before != (off_t)strlen(line) + 1 || !apply(line))
                fprintf(stderr, "server: skipping invalid journal record\n");
            before = after;
        }
        /* journal_next returns zero on both EOF and a failed read. */
        struct stat info;
        if (fstat(rd, &info) < 0 || lseek(rd, 0, SEEK_CUR) != info.st_size) {
            fprintf(stderr, "server: incomplete journal read\n");
            return 1;
        }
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

    pthread_t timer;
    if (pthread_create(&timer, NULL, scheduler, NULL) != 0) return 1;
    pthread_detach(timer);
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
