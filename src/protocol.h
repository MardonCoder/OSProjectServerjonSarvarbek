#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include "util/net.h"

/* Stopped jobs keep their pipe and PID, but do not consume an active slot. */
#define MAX_K 64
#define MAX_RESIDENT (MAX_K + 64)

#define MAX_LINE_LEN   4096
#define MAX_OUTPUT_LEN 65536 // 64 KiB minimum required by §4 

/*
 * Issue #5 (2d): Reliable full-buffer write.
 * Single write() is not guaranteed to send all bytes over TCP.
 * Returns 0 on success, -1 on error.
 */
/**
 * static inline в .h: Заголовочный файл включается директивой #include в несколько .c-файлов. Из-за модификатора 
 * static каждая единица трансляции получает свою собственную, изолированную копию функции с внутренним связыванием.
 * гарантированно записывает ровно len байт из буфера buf в fd
 * void * - нетипизированный указатель (указатель на сырую память рандомного типа)
 * const - обещает только считывать данные из buf, но не изменять
*/
static inline int proto_write_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf; // корректная арифметика указателей
    size_t total = 0; // счётчик записанных данных
    while (total < len) {
        ssize_t written = write(fd, p + total, len - total); // если запись будет прервана вернёт ровно количество записанных байтов
        if (written < 0) {  // обработка ошибок записи
            if (errno == EINTR) continue;  // был прерван перехваченным сигналом, до конца записи. Игнорируем
            return -1; // ну или капец
        }
        if (written == 0) return -1; // завершился без записи, скорее всего разрыв соединения (фатальная ошибка)
        total += (size_t)written;
    }
    return 0;
}

/*
 * Issue #5 (2d): Safe line reader that handles mid-message client death.
 * Unlike read_line() in net.h, this function ONLY succeeds if '\n' is received.
 *
 * Returns:
 *   >= 0 : length of line read (excluding '\n', null-terminated) (session continues)
 *   -1   : clean EOF before any bytes were read (peer closed connection normally) (end of session)
 *   -2   : broken frame! Peer died mid-line (EOF after >=1 bytes without '\n') or read error
 *   -3   : line exceeded buffer size (overflow protection)
 */
static inline int proto_read_line(int fd, char *buf, size_t size) {
    if (size == 0) return -3;
    size_t n = 0;
    char ch;

    while (n < size - 1) {
        ssize_t r = read(fd, &ch, 1); // считывает ровно по одному байту
        if (r < 0) {
            if (errno == EINTR) continue;
            buf[n] = '\0';
            return -2; /* Read error */
        }
        if (r == 0) {
            /* EOF reached before '\n' */
            buf[n] = '\0';
            if (n == 0) return -1; /* Clean close between messages */
            return -2;             /* Client died halfway through a message! */
        }
        if (ch == '\n') {
            if (n > 0 && buf[n - 1] == '\r') {
                n--; /* Strip optional CR if testing with telnet/nc */
            }
            buf[n] = '\0';
            return (int)n;
        }
        buf[n++] = ch;
    }

    buf[size - 1] = '\0';
    return -3; /* Line too long, no '\n' found within limit */
}

/*
 * Issue #5 (2d) & Issue #4 (2c): Read exact number of raw bytes for FETCH output.
 * Because FETCH output may contain multiple lines and may end without '\n' (§4.5),
 * we read exact byte count announced in "OK <len>\n".
 * Returns 0 on success, -1 on premature EOF or error.
 */
static inline int proto_read_exact(int fd, void *buf, size_t len) {
    char *p = (char *)buf;
    size_t total = 0;
    while (total < len) {
        ssize_t r = read(fd, p + total, len - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) {
            return -1; /* Premature EOF before all bytes arrived */
        }
        total += (size_t)r;
    }
    return 0;
}

#endif /* PROTOCOL_H */