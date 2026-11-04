#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "protocol.h"

#define TEAM_NUMBER "T9"

/**
 * !!!!!!МИНИМАЛЬНЫЙ КАРКАС ДЛЯ ТЕСТА, НЕ ГОТОВЫЙ СЕРВЕР!!!!!!
 * Тот кто ответственнен за него, поменяйте потом, но чтобы ничего нахуй не сломалось
 * 
 * принимает подключения через server_listen / server_accept из net.h и отвечает по вашему протоколу.
 */

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <port>\n", argv[0]);
        return 1;
    }

    int port = atoi(argv[1]);
    int listen_fd = server_listen(port); /* Из net.h */

    /* Точная стартовая строка по контракту §5.2 */
    printf("server: listening on port %d\n", port);
    fflush(stdout);

    int next_job_num = 1;
    char last_id[32] = "";

    while (1) {
        int c = server_accept(listen_fd); /* Из net.h */
        char line[MAX_LINE_LEN];

        int n = proto_read_line(c, line, sizeof(line));
        if (n == -2) {
            /* Issue #5 (2d): Клиент умер на полуслове (EOF без '\n') */
            fprintf(stderr, "server: client died mid-request, dropping frame\n");
            close(c);
            continue;
        }
        if (n < 0) {
            close(c);
            continue;
        }

        char resp[MAX_LINE_LEN];
        if (strncmp(line, "CLIENT SUBMIT ", 14) == 0) {
            snprintf(last_id, sizeof(last_id), "%s-%d", TEAM_NUMBER, next_job_num++);
            int len = snprintf(resp, sizeof(resp), "ID %s\n", last_id);
            proto_write_all(c, resp, (size_t)len);
            printf("server: job accepted %s\n", last_id);
            fflush(stdout);
        } else if (strncmp(line, "CLIENT STATUS ", 14) == 0) {
            const char *id = line + 14;
            int len;
            if (strcmp(id, last_id) == 0) {
                len = snprintf(resp, sizeof(resp), "STATE %s DONE 0\n", id);
            } else {
                len = snprintf(resp, sizeof(resp), "ERR %s UNKNOWN\n", id);
            }
            proto_write_all(c, resp, (size_t)len);
        } else if (strncmp(line, "CLIENT CANCEL ", 14) == 0) {
            const char *id = line + 14;
            int len;
            if (strcmp(id, last_id) == 0) {
                len = snprintf(resp, sizeof(resp), "OK %s CANCELLED\n", id);
            } else {
                len = snprintf(resp, sizeof(resp), "ERR %s UNKNOWN\n", id);
            }
            proto_write_all(c, resp, (size_t)len);
        } else if (strncmp(line, "CLIENT FETCH ", 13) == 0) {
            const char *id = line + 13;
            if (strcmp(id, last_id) == 0) {
                const char *demo_out = "hello\n";
                size_t out_len = strlen(demo_out);
                int len = snprintf(resp, sizeof(resp), "OK %zu\n", out_len);
                proto_write_all(c, resp, (size_t)len);
                proto_write_all(c, demo_out, out_len);
            } else {
                int len = snprintf(resp, sizeof(resp), "ERR %s UNKNOWN\n", id);
                proto_write_all(c, resp, (size_t)len);
            }
        }

        close(c);
    }

    close(listen_fd);
    return 0;
}