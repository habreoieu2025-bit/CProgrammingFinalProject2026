/*
 * protocol.c - Implementation of the helper functions declared in protocol.h
 */
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include "protocol.h"

/* ------------------------------------------------------------------------
 * net_init
 * Prepares the networking layer.
 *  - Windows: WSAStartup() must be called before using any socket function.
 *  - Linux/macOS: we ignore SIGPIPE. Without this, writing to a socket that
 *    the other side already closed would KILL the whole server process.
 * Returns 0 on success, -1 on failure.
 * ---------------------------------------------------------------------- */
int net_init(void)
{
#ifdef _WIN32
    WSADATA wsa;
    return (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) ? 0 : -1;
#else
    signal(SIGPIPE, SIG_IGN);
    return 0;
#endif
}

/* net_cleanup: undo net_init (only needed on Windows). */
void net_cleanup(void)
{
#ifdef _WIN32
    WSACleanup();
#endif
}

/* ------------------------------------------------------------------------
 * net_error
 * Prints "msg" followed by the reason of the last network error.
 * ---------------------------------------------------------------------- */
void net_error(const char *msg)
{
#ifdef _WIN32
    fprintf(stderr, "%s (Winsock error %d)\n", msg, WSAGetLastError());
#else
    perror(msg);
#endif
}

/* ------------------------------------------------------------------------
 * hash_string
 * Computes the classic "djb2" hash of a string (32 bits). It is used so the
 * access code is never sent as readable text. NOTE: djb2 is a simple
 * teaching hash, NOT a cryptographic one (see the project document).
 * ---------------------------------------------------------------------- */
uint32_t hash_string(const char *s)
{
    uint32_t hash = 5381;
    while (*s) {
        hash = ((hash << 5) + hash) + (unsigned char)*s;   /* hash * 33 + c */
        s++;
    }
    return hash;
}

/* ------------------------------------------------------------------------
 * is_valid_name
 * A username / room name is valid when it has between 1 and maxlen
 * characters and only contains letters, digits, '_' or '-'.
 * This prevents spaces (which would break our protocol) and strange symbols.
 * Returns 1 if valid, 0 otherwise.
 * ---------------------------------------------------------------------- */
int is_valid_name(const char *s, size_t maxlen)
{
    size_t len = strlen(s);
    size_t i;

    if (len == 0 || len > maxlen)
        return 0;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '_' && c != '-')
            return 0;
    }
    return 1;
}

/* names_equal: compares two names ignoring upper/lower case.
 * Returns 1 if equal, 0 otherwise. ("Alice" and "alice" are the same user) */
int names_equal(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        a++;
        b++;
    }
    return *a == *b;   /* both must have reached the end '\0' */
}

/* to_lowercase: converts a string to lower case, in place. */
void to_lowercase(char *s)
{
    for (; *s; s++)
        *s = (char)tolower((unsigned char)*s);
}

/* ------------------------------------------------------------------------
 * next_token
 * Cuts the next space-separated word out of the string *cursor.
 *   - Skips leading spaces, writes '\0' after the word and moves *cursor
 *     just after it, so you can call it again to get the following word.
 *   - Returns a pointer to the word, or NULL if there are no more words.
 * Example: p = "/msg bob hi there";  next_token(&p) -> "/msg", then "bob";
 *          p now points to "hi there" (the rest of the message).
 * ---------------------------------------------------------------------- */
char *next_token(char **cursor)
{
    char *p = *cursor;
    char *start;

    if (p == NULL)
        return NULL;
    while (*p == ' ')
        p++;
    if (*p == '\0') {
        *cursor = p;
        return NULL;
    }
    start = p;
    while (*p && *p != ' ')
        p++;
    if (*p) {
        *p = '\0';
        p++;
    }
    *cursor = p;
    return start;
}

/* ------------------------------------------------------------------------
 * set_socket_timeouts
 * Sets how long recv() / send() may block on this socket (0 = no limit).
 * When the time runs out the call fails, so recv_line()/send_line() return
 * -1 and the caller treats it like a lost connection.
 *  - Windows wants the time as a DWORD in milliseconds.
 *  - Linux/macOS want a struct timeval.
 * ---------------------------------------------------------------------- */
void set_socket_timeouts(socket_t sock, int recv_seconds, int send_seconds)
{
#ifdef _WIN32
    DWORD r = (DWORD)recv_seconds * 1000, s = (DWORD)send_seconds * 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&r, sizeof r);
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char *)&s, sizeof s);
#else
    struct timeval r, s;
    r.tv_sec = recv_seconds; r.tv_usec = 0;
    s.tv_sec = send_seconds; s.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &r, sizeof r);
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &s, sizeof s);
#endif
}

/* ------------------------------------------------------------------------
 * send_all
 * send() may transmit FEWER bytes than requested (TCP is a byte stream), so
 * we repeat until all "len" bytes have gone out.
 * Returns 0 on success, -1 if the connection failed.
 * ---------------------------------------------------------------------- */
int send_all(socket_t sock, const char *data, size_t len)
{
    size_t sent = 0;

    while (sent < len) {
        int n = (int)send(sock, data + sent, (int)(len - sent), 0);
        if (n <= 0)
            return -1;
        sent += (size_t)n;
    }
    return 0;
}

/* send_line: sends "text" followed by '\n' (our message delimiter).
 * Returns 0 on success, -1 on error. */
int send_line(socket_t sock, const char *text)
{
    if (send_all(sock, text, strlen(text)) < 0)
        return -1;
    return send_all(sock, "\n", 1);
}

/* ------------------------------------------------------------------------
 * recv_line
 * TCP does not keep message boundaries: one recv() can return half a message
 * or two messages glued together. To get exactly one message we read byte by
 * byte until we find '\n'. (Simple, and fast enough for a chat.)
 *
 *  - '\r' and control characters are dropped (security: stops people from
 *    sending terminal escape codes to other users).
 *  - Lines longer than size-1 are cut: extra characters are read but thrown
 *    away, so the buffer can never overflow.
 * Returns the line length (0 for an empty line) or -1 if the connection
 * was closed / failed.
 * ---------------------------------------------------------------------- */
int recv_line(socket_t sock, char *buf, size_t size)
{
    size_t len = 0;
    char c;

    for (;;) {
        int n = (int)recv(sock, &c, 1, 0);
        if (n <= 0)
            return -1;                       /* closed or error            */
        if (c == '\n')
            break;                           /* end of the message         */
        if (c == '\r' || (unsigned char)c < 32 || c == 127)
            continue;                        /* ignore control characters  */
        if (len < size - 1)
            buf[len++] = c;                  /* store, but never overflow  */
    }
    buf[len] = '\0';
    return (int)len;
}
