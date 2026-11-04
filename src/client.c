#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ctype.h>
#include <limits.h>
#include <netdb.h>
#include <sys/socket.h>
#include "protocol.h"

/*
 * Issue #3 (2b): Connection helper matching §5.2 contract.
 * On failure, prints "client: cannot connect to <host>:<port>" to stderr and exits with 3.
 */
/**
 * реализует установку клиентского TCP-соединения с заданным хостом и портом по протоколу IPv4
 * const char *port_str: Строковое представление порта (используется исключительно для форматирования сообщения об ошибке)
 * 
 * addrinfo - структура для хранения сетевого адреса
 * hints - Служит входным параметром для getaddrinfo(). Задает фильтры поиска: в коде через нее указывают, что нужны только 
 * IPv4 (ai_family = AF_INET) и только TCP-потоки (ai_socktype = SOCK_STREAM).
 * res - Функция getaddrinfo динамически выделяет память в куче (через malloc) и формирует односвязный список всех найденных 
 * IP-адресов хоста, сохраняя указатель на первый элемент списка в res.
 * rp - курсор
 * 
 * memset - заполняет область заданным батом
 * 
 * getaddrinfo - преобразует человекочитаемое имя хоста (домен или IP) и имя сервиса (порт) в системные бинарные структуры 
 * сетевых адресов (struct sockaddr), готовые для передачи в вызовы socket(), bind() и connect().
 */
static int client_connect_contract(const char *host, const char *port_str, int port) {
    // преобразуем числовой порт в массив символов для использования в getaddrinfo()
    char portbuf[16];
    snprintf(portbuf, sizeof(portbuf), "%d", port); // snprintf - форматирует и записывает в массив char

    struct addrinfo hints, *res = NULL, *rp = NULL;
    memset(&hints, 0, sizeof(hints));  // зануляет
    hints.ai_family   = AF_INET;  // IPv4 только адреса
    hints.ai_socktype = SOCK_STREAM;  // TCP только

    if (getaddrinfo(host, portbuf, &hints, &res) != 0) { //
        fprintf(stderr, "client: cannot connect to %s:%s\n", host, port_str);
        exit(3);
    }

    // идёт подключение к одному серверу через перебор всех его адрессов
    int fd = -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd == -1) continue;
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res); 

    if (fd == -1) {
        fprintf(stderr, "client: cannot connect to %s:%s\n", host, port_str);
        exit(3);
    }
    return fd;
}

/* Helper to validate integer arguments (port, timeout, priority) */
static int parse_int_strict(const char *str, int min_val, int max_val, int *out) {
    if (str == NULL || *str == '\0') return -1;
    char *endptr = NULL;
    long val = strtol(str, &endptr, 10);
    if (*endptr != '\0' || val < min_val || val > max_val) return -1;
    *out = (int)val;
    return 0;
}

/*
 * Issue #4 (2c): Verb 1 - submit "<command>" <timeout> [priority]
 * Prints new job id alone on one line (e.g. T12-7) and exits with 0.
 */
/**
 * реализует логику клиентской команды submit: валидирует входные параметры, формирует и отправляет сетевой текстовый
 * запрос на сервер для постановки задачи в очередь, считывает ответ и выводит полученный идентификатор задачи (job_id)
 * в stdout.
 * 
 * **argv - указатель на массив строк (*argv - указатель на строку (массив символов))
 * 
 * Ожидается строго 6 или 7 аргументов:
 * argv[0] — имя бинарного файла.
 * argv[1], argv[2] — хост и порт (обрабатываются вызывающим кодом до вызова этой функции).
 * argv[3] — глагол (submit).
 * argv[4] — строка запускаемой команды (cmd).
 * argv[5] — таймаут выполнения в секундах.
 * argv[6] — опциональный приоритет задачи.
 * При несовпадении выводится справка по использованию в stderr, функция возвращает 1.
 */
static int handle_submit(int fd, int argc, char **argv) {
    if (argc != 6 && argc != 7) {
        fprintf(stderr, "Usage: %s <host> <port> submit \"<command>\" <timeout> [priority]\n", argv[0]);
        return 1;
    }

    const char *cmd = argv[4];
    int timeout = 0;
    int priority = 0; /* Default priority is 0 (§4.3) */

    if (parse_int_strict(argv[5], 1, INT_MAX, &timeout) != 0) {
        fprintf(stderr, "client: invalid timeout (must be integer >= 1)\n");
        return 1;
    }
    if (argc == 7 && parse_int_strict(argv[6], 0, 9, &priority) != 0) {
        fprintf(stderr, "client: invalid priority (must be integer 0..9)\n");
        return 1;
    }

    char req[MAX_LINE_LEN];
    int len = snprintf(req, sizeof(req), "CLIENT SUBMIT %d %d %s\n", timeout, priority, cmd);
    if (len < 0 || (size_t)len >= sizeof(req)) {
        fprintf(stderr, "client: command too long\n");
        return 1;
    }

    if (proto_write_all(fd, req, (size_t)len) != 0) return 1;

    char resp[MAX_LINE_LEN];
    if (proto_read_line(fd, resp, sizeof(resp)) < 0) return 1;

    /* Expected: "ID <job_id>" */
    if (strncmp(resp, "ID ", 3) == 0) {
        printf("%s\n", resp + 3);
        return 0;
    }

    fprintf(stderr, "client: unexpected response: %s\n", resp);
    return 1;
}

/*
 * Issue #4 (2c): Verb 2 - status <id>
 * Prints "<id> QUEUED", "<id> RUNNING", "<id> DONE <code>",
 * "<id> KILLED TIMEOUT", "<id> KILLED SIGNAL <sig>", or "<id> CANCELLED" (exit 0).
 * If unknown id: prints "<id> UNKNOWN" (exit 2).
 */
/**
 * Функция handle_status реализует клиентскую обработку команды status <id>: отправляет запрос на сервер через 
 * сетевой сокет, принимает текстовый ответ по протоколу, выводит результат в stdout и возвращает соответствующий 
 * код завершения.
 */
static int handle_status(int fd, int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "Usage: %s <host> <port> status <id>\n", argv[0]);
        return 1;
    }

    const char *id = argv[4];
    char req[MAX_LINE_LEN];
    int len = snprintf(req, sizeof(req), "CLIENT STATUS %s\n", id);
    if (proto_write_all(fd, req, (size_t)len) != 0) return 1;

    char resp[MAX_LINE_LEN];
    if (proto_read_line(fd, resp, sizeof(resp)) < 0) return 1;

    if (strncmp(resp, "STATE ", 6) == 0) {
        printf("%s\n", resp + 6);
        return 0;
    }
    if (strncmp(resp, "ERR ", 4) == 0 && strstr(resp, " UNKNOWN") != NULL) {
        printf("%s\n", resp + 4);
        return 2;
    }

    fprintf(stderr, "client: unexpected response: %s\n", resp);
    return 1;
}

/*
 * Issue #4 (2c): Verb 3 - cancel <id>
 * Prints "<id> CANCELLED" (exit 0).
 * If already finished: "<id> ALREADY FINISHED" (exit 1).
 * If unknown id: "<id> UNKNOWN" (exit 2).
 */
/**
 * реализует клиентскую обработку команды отмены задачи по её идентификатору (cancel <id>), взаимодействуя с сервером 
 * по сетевому сокету fd.
 */
static int handle_cancel(int fd, int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "Usage: %s <host> <port> cancel <id>\n", argv[0]);
        return 1;
    }

    const char *id = argv[4];
    char req[MAX_LINE_LEN];
    int len = snprintf(req, sizeof(req), "CLIENT CANCEL %s\n", id);
    if (proto_write_all(fd, req, (size_t)len) != 0) return 1;

    char resp[MAX_LINE_LEN];
    if (proto_read_line(fd, resp, sizeof(resp)) < 0) return 1;

    if (strncmp(resp, "OK ", 3) == 0) {
        printf("%s\n", resp + 3);
        return 0;
    }
    if (strncmp(resp, "ERR ", 4) == 0) {
        if (strstr(resp, " UNKNOWN") != NULL) {
            printf("%s\n", resp + 4);
            return 2;
        }
        if (strstr(resp, " ALREADY FINISHED") != NULL) {
            printf("%s\n", resp + 4);
            return 1;
        }
    }

    fprintf(stderr, "client: unexpected response: %s\n", resp);
    return 1;
}

/*
 * Issue #4 (2c): Verb 4 - fetch <id>
 * Prints captured output byte for byte, nothing added (exit 0).
 * If job has not finished: nothing on stdout, "<id> NOT FINISHED" on stderr (exit 1).
 * If unknown id: "<id> UNKNOWN" on stdout (exit 2).
 */
/**
 * реализует клиентскую обработку команды fetch <id>: отправляет запрос на сервер по открытому сокету fd, принимает 
 * бинарный вывод завершенной задачи и выводит его в поток в соответствии со спецификацией протокола.
 */
static int handle_fetch(int fd, int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "Usage: %s <host> <port> fetch <id>\n", argv[0]);
        return 1;
    }

    const char *id = argv[4];
    char req[MAX_LINE_LEN];
    int len = snprintf(req, sizeof(req), "CLIENT FETCH %s\n", id);
    if (proto_write_all(fd, req, (size_t)len) != 0) return 1;

    char resp[MAX_LINE_LEN];
    if (proto_read_line(fd, resp, sizeof(resp)) < 0) return 1;

    /* Case 1: "OK <byte_length>" followed by <byte_length> raw bytes */
    if (strncmp(resp, "OK ", 3) == 0) {
        int byte_len = 0;
        if (parse_int_strict(resp + 3, 0, MAX_OUTPUT_LEN * 16, &byte_len) != 0) {
            return 1;
        }
        if (byte_len == 0) return 0;

        char *buf = malloc((size_t)byte_len);
        if (!buf) return 1;

        if (proto_read_exact(fd, buf, (size_t)byte_len) != 0) {
            free(buf);
            return 1;
        }
        /* Write exact bytes to stdout (STDOUT_FILENO) with nothing added */
        int write_res = proto_write_all(STDOUT_FILENO, buf, (size_t)byte_len);
        free(buf);
        return (write_res == 0) ? 0 : 1;
    }

    /* Case 2: Errors */
    if (strncmp(resp, "ERR ", 4) == 0) {
        if (strstr(resp, " UNKNOWN") != NULL) {
            printf("%s\n", resp + 4);
            return 2;
        }
        if (strstr(resp, " NOT FINISHED") != NULL) {
            fprintf(stderr, "%s\n", resp + 4); /* Strictly to stderr per §5.3! */
            return 1;
        }
    }

    fprintf(stderr, "client: unexpected response: %s\n", resp);
    return 1;
}

/**
 * парсинг базовых аргументов командной строки, установка сетевого соединения с сервером, диспетчеризация вызовов 
 * соответствующих команд (глаголов/verbs) и корректное закрытие сокета.
 */
int main(int argc, char **argv) {
    /* Issue #3 (2b): CLI argument parsing */
    if (argc < 5) {
        fprintf(stderr, "Usage: %s <server-host> <server-port> <verb> [args...]\n", argv[0]);
        return 1;
    }

    const char *host = argv[1];
    const char *port_str = argv[2];
    const char *verb = argv[3];

    int port = 0;
    if (parse_int_strict(port_str, 1, 65535, &port) != 0) {
        fprintf(stderr, "client: cannot connect to %s:%s\n", host, port_str);
        return 3;
    }

    /* Issue #3 (2b): Connect or exit with code 3 */
    int fd = client_connect_contract(host, port_str, port);

    int exit_code = 1;
    if (strcmp(verb, "submit") == 0) {
        exit_code = handle_submit(fd, argc, argv);
    } else if (strcmp(verb, "status") == 0) {
        exit_code = handle_status(fd, argc, argv);
    } else if (strcmp(verb, "cancel") == 0) {
        exit_code = handle_cancel(fd, argc, argv);
    } else if (strcmp(verb, "fetch") == 0) {
        exit_code = handle_fetch(fd, argc, argv);
    } else {
        fprintf(stderr, "client: unknown verb '%s'\n", verb);
        exit_code = 1;
    }

    close(fd); /* Hygiene: always close descriptor (§4.4) */
    return exit_code;
}