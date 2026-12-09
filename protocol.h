/*
 * protocol.h - Shared definitions and helper functions used by BOTH the
 *              server and the client (constants, text helpers, and the
 *              "send a line / receive a line" functions).
 *
 * THE CHAT PROTOCOL (text based, one message per line, terminated by '\n')
 *
 *   Client -> Server
 *     LOGIN <username> <access-code-hash>   first line sent after connecting
 *     <text>                                chat message to the current room
 *     /help /msg /join /leave /rooms /users /who /quit   commands
 *
 *   Server -> Client
 *     Plain text lines that the client simply prints on the screen.
 *     Lines starting with "OK" or "ERR" are replies to a login/command.
 */
#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include "platform.h"

#define DEFAULT_PORT  5100        /* port used when none is given         */
#define MAX_LINE      512         /* longest line a client may send       */
#define MAX_OUT       1024        /* longest line the server may send     */
#define NAME_MAXLEN   15          /* longest username (characters)        */
#define ROOM_MAXLEN   20          /* longest room name (characters)       */
#define DEFAULT_ROOM  "general"   /* room every user starts in            */

/* ---- network setup / error reporting ---------------------------------- */
int      net_init(void);                 /* call once at program start     */
void     net_cleanup(void);              /* call once at program end       */
void     net_error(const char *msg);     /* print msg + the system error   */

/* ---- text helpers ------------------------------------------------------ */
uint32_t hash_string(const char *s);                    /* djb2 hash       */
int      is_valid_name(const char *s, size_t maxlen);   /* 1 = valid       */
int      names_equal(const char *a, const char *b);     /* case-insens.    */
void     to_lowercase(char *s);                         /* in place        */
char    *next_token(char **cursor);                     /* split by spaces */

/* ---- sending and receiving whole lines over a TCP socket --------------- */
int      send_all(socket_t sock, const char *data, size_t len);
int      send_line(socket_t sock, const char *text);
int      recv_line(socket_t sock, char *buf, size_t size);
void     set_socket_timeouts(socket_t sock, int recv_seconds, int send_seconds);

#endif /* PROTOCOL_H */
