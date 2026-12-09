/*
 * server.c - Multi-threaded chat server (TCP)
 *
 * HOW IT WORKS
 *   - main() creates a TCP socket, bind()s it to a port, listen()s and then
 *     loops forever calling accept().
 *   - For every client that connects, a NEW THREAD (client_thread) is
 *     started. That thread logs the user in and then reads their messages
 *     until they disconnect. This way many users are served at the same time.
 *   - All connected clients live in ONE shared array (clients[]). Because
 *     several threads use it, every access is protected with a MUTEX.
 *   - A "room" (group chat) is just the name stored in each client's `room`
 *     field. A room exists as long as somebody is in it.
 *
 * USAGE:  ./server [port] [access-code]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <pthread.h>
#include "protocol.h"

#define MAX_CLIENTS 50          /* maximum users connected at once         */
#define LOGIN_TIMEOUT 30        /* seconds a new client has to send LOGIN  */
#define SEND_TIMEOUT   5        /* seconds before a client that does not
                                   read its messages is disconnected       */

/* Life cycle of one slot of the clients[] array */
enum { SLOT_FREE = 0,           /* nobody here                             */
       SLOT_CONNECTED,          /* connected, but not logged in yet        */
       SLOT_ONLINE };           /* logged in, can chat                     */

/* Everything the server knows about one connected user */
typedef struct {
    int      state;                     /* SLOT_FREE / CONNECTED / ONLINE  */
    socket_t sock;                      /* socket used to talk to the user */
    char     name[NAME_MAXLEN + 1];     /* username                        */
    char     room[ROOM_MAXLEN + 1];     /* room the user is currently in   */
    char     ip[16];                    /* "a.b.c.d" (for the server log)  */
    int      port;                      /* client's port (for the log)     */
} Client;

static Client          clients[MAX_CLIENTS];                 /* shared data */
static pthread_mutex_t clients_lock = PTHREAD_MUTEX_INITIALIZER;
static int             use_access_code = 0;    /* 1 if server has a code   */
static uint32_t        access_code_hash = 0;   /* hash of that code        */

/* Help text sent by the /help command */
static const char *HELP_TEXT =
    "Commands:\n"
    "  /help               show this help\n"
    "  /msg <user> <text>  send a private message to one user\n"
    "  /join <room>        join (or create) a group chat room\n"
    "  /leave              go back to the #general room\n"
    "  /rooms              list the active rooms\n"
    "  /users              list the users in your current room\n"
    "  /who                list everybody who is online\n"
    "  /quit               disconnect\n"
    "Anything else you type is sent to everyone in your current room.";

/* ------------------------------------------------------------------------
 * log_event: prints one line to the server console, e.g. "[server] ...".
 * The whole line is built first and printed with ONE printf so lines
 * written by different threads do not get mixed together.
 * ---------------------------------------------------------------------- */
static void log_event(const char *fmt, ...)
{
    char buf[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    printf("[server] %s\n", buf);
    fflush(stdout);
}

/* ------------------------------------------------------------------------
 * refuse_client: politely rejects a connection when the server is full.
 * We send the error, then use select() to wait (max 1 second) until the
 * client's LOGIN line arrives and read it. If we closed the socket with
 * unread data still waiting, the operating system would reset the
 * connection and the client could miss our error message.
 * ---------------------------------------------------------------------- */
static void refuse_client(socket_t sock, const char *msg)
{
    fd_set         readable;
    struct timeval timeout;
    char           discard[MAX_LINE];

    send_line(sock, msg);
    FD_ZERO(&readable);
    FD_SET(sock, &readable);
    timeout.tv_sec  = LOGIN_TIMEOUT;   /* the user needs time to type the
                                          name and code before LOGIN is sent */
    timeout.tv_usec = 0;
    if (select((int)sock + 1, &readable, NULL, NULL, &timeout) > 0)
        recv(sock, discard, sizeof discard, 0);
    CLOSE_SOCKET(sock);
}

/* refuse_thread: runs refuse_client() in its own thread, so waiting for the
 * refused client never blocks the accept() loop in main(). */
static void *refuse_thread(void *arg)
{
    socket_t sock = *(socket_t *)arg;
    free(arg);
    refuse_client(sock, "ERR Server is full, try again later");
    return NULL;
}

/* ------------------------------------------------------------------------
 * send_to: sends one line to ONE client.
 * The mutex guarantees two threads never write to the same socket at the
 * same time (which could mix their bytes) and that the slot is not closed
 * while we are writing to it.
 * ---------------------------------------------------------------------- */
static void send_locked(Client *c, const char *msg)
{
    /* Caller holds clients_lock. If the send fails or times out (client
     * stopped reading), shut the socket down: that makes the client's own
     * thread get an error from recv() and remove it. Nobody can freeze the
     * server by not reading. */
    if (send_line(c->sock, msg) < 0)
        shutdown(c->sock, SHUTDOWN_BOTH);
}

static void send_to(Client *c, const char *msg)
{
    pthread_mutex_lock(&clients_lock);
    if (c->state != SLOT_FREE)
        send_locked(c, msg);
    pthread_mutex_unlock(&clients_lock);
}

/* ------------------------------------------------------------------------
 * broadcast_room: sends one line to EVERY logged-in user of a room,
 * except the client "skip" (pass NULL to include everybody).
 * ---------------------------------------------------------------------- */
static void broadcast_room(const char *room, const char *msg, const Client *skip)
{
    int i;

    pthread_mutex_lock(&clients_lock);
    for (i = 0; i < MAX_CLIENTS; i++) {
        Client *o = &clients[i];
        if (o->state == SLOT_ONLINE && o != skip && strcmp(o->room, room) == 0)
            send_locked(o, msg);
    }
    pthread_mutex_unlock(&clients_lock);
}

/* ------------------------------------------------------------------------
 * find_by_name_locked: looks for a logged-in user by name (any case).
 * Returns a pointer to the client or NULL. The caller MUST already hold
 * clients_lock (that is what "_locked" means).
 * ---------------------------------------------------------------------- */
static Client *find_by_name_locked(const char *name)
{
    int i;

    for (i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].state == SLOT_ONLINE && names_equal(clients[i].name, name))
            return &clients[i];
    return NULL;
}

/* ------------------------------------------------------------------------
 * remove_client: frees the slot of a user who left or lost connection:
 * closes the socket and tells the rest of the room.
 * After this call the thread must not use `c` any more.
 * ---------------------------------------------------------------------- */
static void remove_client(Client *c)
{
    char name[NAME_MAXLEN + 1], room[ROOM_MAXLEN + 1], out[MAX_OUT];
    int  was_online;

    pthread_mutex_lock(&clients_lock);
    was_online = (c->state == SLOT_ONLINE);
    snprintf(name, sizeof name, "%s", c->name);   /* keep copies for later */
    snprintf(room, sizeof room, "%s", c->room);
    CLOSE_SOCKET(c->sock);
    c->state = SLOT_FREE;                          /* slot can be reused    */
    pthread_mutex_unlock(&clients_lock);

    if (was_online) {
        snprintf(out, sizeof out, "* %s left the chat", name);
        broadcast_room(room, out, NULL);
        log_event("%s disconnected", name);
    }
}

/* ------------------------------------------------------------------------
 * handle_login: the FIRST line from a new client must be
 *       LOGIN <username> <access-code-hash>
 * Checks the format, the username, the access code and that the name is not
 * taken. Returns 0 if the user is now logged in, -1 otherwise (an "ERR ..."
 * line has already been sent to the client).
 * ---------------------------------------------------------------------- */
static int handle_login(Client *c)
{
    char     line[MAX_LINE];
    char    *p = line, *cmd, *name, *hash;
    uint32_t received_hash = 0;

    if (recv_line(c->sock, line, sizeof line) < 0)
        return -1;                                 /* client vanished       */

    cmd  = next_token(&p);
    name = next_token(&p);
    hash = next_token(&p);

    if (cmd == NULL || strcmp(cmd, "LOGIN") != 0 || name == NULL) {
        send_line(c->sock, "ERR Protocol error: expected LOGIN <name> <code>");
        return -1;
    }
    if (!is_valid_name(name, NAME_MAXLEN)) {
        send_line(c->sock, "ERR Invalid username (1-15 letters, digits, _ or -)");
        return -1;
    }
    if (use_access_code) {                         /* check the access code */
        if (hash != NULL)
            received_hash = (uint32_t)strtoul(hash, NULL, 16);
        if (hash == NULL || received_hash != access_code_hash) {
            send_line(c->sock, "ERR Wrong access code");
            log_event("rejected login from %s:%d (wrong access code)", c->ip, c->port);
            return -1;
        }
    }

    /* Check the name and register the user in ONE locked step, so two people
     * cannot grab the same name at the same moment. */
    pthread_mutex_lock(&clients_lock);
    if (find_by_name_locked(name) != NULL) {
        pthread_mutex_unlock(&clients_lock);
        send_line(c->sock, "ERR That username is already in use");
        return -1;
    }
    snprintf(c->name, sizeof c->name, "%s", name);
    snprintf(c->room, sizeof c->room, "%s", DEFAULT_ROOM);
    c->state = SLOT_ONLINE;
    pthread_mutex_unlock(&clients_lock);
    return 0;
}

/* ------------------------------------------------------------------------
 * join_room: moves a user to another room (creating it if nobody is there)
 * and announces it to the old and the new room.
 * ---------------------------------------------------------------------- */
static void join_room(Client *c, const char *room)
{
    char old[ROOM_MAXLEN + 1], out[MAX_OUT];

    if (strcmp(c->room, room) == 0) {
        snprintf(out, sizeof out, "You are already in #%s.", room);
        send_to(c, out);
        return;
    }

    pthread_mutex_lock(&clients_lock);
    snprintf(old, sizeof old, "%s", c->room);
    snprintf(c->room, sizeof c->room, "%s", room);
    pthread_mutex_unlock(&clients_lock);

    snprintf(out, sizeof out, "* %s left #%s", c->name, old);
    broadcast_room(old, out, c);
    snprintf(out, sizeof out, "* %s joined #%s", c->name, c->room);
    broadcast_room(c->room, out, c);
    snprintf(out, sizeof out, "You are now in #%s.", c->room);
    send_to(c, out);
    log_event("%s moved from #%s to #%s", c->name, old, c->room);
}

/* ------------------------------------------------------------------------
 * list_rooms: answers /rooms with every active room and its user count.
 * ---------------------------------------------------------------------- */
static void list_rooms(Client *c)
{
    char out[4096];
    int  len, i, j, count;

    len = snprintf(out, sizeof out, "Active rooms:");
    pthread_mutex_lock(&clients_lock);
    for (i = 0; i < MAX_CLIENTS; i++) {
        int already_listed = 0;
        if (clients[i].state != SLOT_ONLINE)
            continue;
        /* skip this room if an earlier slot already belongs to it */
        for (j = 0; j < i; j++)
            if (clients[j].state == SLOT_ONLINE &&
                strcmp(clients[j].room, clients[i].room) == 0)
                already_listed = 1;
        if (already_listed)
            continue;
        count = 0;
        for (j = i; j < MAX_CLIENTS; j++)
            if (clients[j].state == SLOT_ONLINE &&
                strcmp(clients[j].room, clients[i].room) == 0)
                count++;
        if (len < (int)sizeof out - 64)
            len += snprintf(out + len, sizeof out - (size_t)len,
                            "\n  #%s (%d user%s)", clients[i].room, count,
                            count == 1 ? "" : "s");
    }
    pthread_mutex_unlock(&clients_lock);
    send_to(c, out);
}

/* ------------------------------------------------------------------------
 * list_users: answers /users (only the current room, all_rooms = 0) and
 * /who (everybody online, all_rooms = 1).
 * ---------------------------------------------------------------------- */
static void list_users(Client *c, int all_rooms)
{
    char out[4096];
    int  len, i;

    if (all_rooms)
        len = snprintf(out, sizeof out, "Users online:");
    else
        len = snprintf(out, sizeof out, "Users in #%s:", c->room);

    pthread_mutex_lock(&clients_lock);
    for (i = 0; i < MAX_CLIENTS; i++) {
        Client *o = &clients[i];
        if (o->state != SLOT_ONLINE)
            continue;
        if (!all_rooms && strcmp(o->room, c->room) != 0)
            continue;
        if (len < (int)sizeof out - 64) {
            if (all_rooms)
                len += snprintf(out + len, sizeof out - (size_t)len,
                                "\n  %s (#%s)", o->name, o->room);
            else
                len += snprintf(out + len, sizeof out - (size_t)len,
                                "\n  %s", o->name);
        }
    }
    pthread_mutex_unlock(&clients_lock);
    send_to(c, out);
}

/* ------------------------------------------------------------------------
 * private_message: sends "text" only to the user called "to" and a copy to
 * the sender, so the sender sees that it was delivered.
 * ---------------------------------------------------------------------- */
static void private_message(Client *c, const char *to, const char *text)
{
    char    out[MAX_OUT];
    Client *target;

    pthread_mutex_lock(&clients_lock);
    target = find_by_name_locked(to);
    if (target == NULL) {
        pthread_mutex_unlock(&clients_lock);
        snprintf(out, sizeof out, "ERR User '%s' is not online", to);
        send_to(c, out);
    } else if (target == c) {
        pthread_mutex_unlock(&clients_lock);
        send_to(c, "ERR You cannot send a private message to yourself");
    } else {
        snprintf(out, sizeof out, "[private from %s] %s", c->name, text);
        send_locked(target, out);
        snprintf(out, sizeof out, "[private to %s] %s", target->name, text);
        send_locked(c, out);
        pthread_mutex_unlock(&clients_lock);
    }
}

/* ------------------------------------------------------------------------
 * handle_input: processes ONE line typed by a logged-in user.
 *   - A line not starting with '/' is a chat message for the current room.
 *   - Otherwise it is a command.
 * Returns 1 if the user asked to quit, 0 otherwise.
 * ---------------------------------------------------------------------- */
static int handle_input(Client *c, char *line)
{
    char  out[MAX_OUT];
    char *p = line, *cmd, *arg, *text;

    if (line[0] != '/') {                          /* normal chat message   */
        snprintf(out, sizeof out, "[#%s] %s: %s", c->room, c->name, line);
        broadcast_room(c->room, out, NULL);
        return 0;
    }

    cmd = next_token(&p);                          /* e.g. "/msg"           */

    if (strcmp(cmd, "/help") == 0) {
        send_to(c, HELP_TEXT);

    } else if (strcmp(cmd, "/msg") == 0) {
        arg = next_token(&p);                      /* the recipient         */
        text = p;
        while (*text == ' ')                       /* skip spaces before it */
            text++;
        if (arg == NULL || *text == '\0')
            send_to(c, "ERR Usage: /msg <user> <text>");
        else
            private_message(c, arg, text);

    } else if (strcmp(cmd, "/join") == 0) {
        arg = next_token(&p);
        if (arg != NULL && arg[0] == '#')          /* accept "#lab" too     */
            arg++;
        if (arg == NULL || !is_valid_name(arg, ROOM_MAXLEN)) {
            send_to(c, "ERR Usage: /join <room> (1-20 letters, digits, _ or -)");
        } else {
            to_lowercase(arg);                     /* rooms are not case-sensitive */
            join_room(c, arg);
        }

    } else if (strcmp(cmd, "/leave") == 0) {
        join_room(c, DEFAULT_ROOM);

    } else if (strcmp(cmd, "/rooms") == 0) {
        list_rooms(c);

    } else if (strcmp(cmd, "/users") == 0) {
        list_users(c, 0);

    } else if (strcmp(cmd, "/who") == 0) {
        list_users(c, 1);

    } else if (strcmp(cmd, "/quit") == 0) {
        send_to(c, "Goodbye!");
        return 1;

    } else {
        send_to(c, "ERR Unknown command. Type /help");
    }
    return 0;
}

/* ------------------------------------------------------------------------
 * client_thread: the function every new thread runs. It serves ONE user
 * from connection to disconnection.
 * ---------------------------------------------------------------------- */
static void *client_thread(void *arg)
{
    Client *c = (Client *)arg;
    char    line[MAX_LINE], out[MAX_OUT];
    int     n;

    /* A client has LOGIN_TIMEOUT seconds to log in; otherwise it could hold
     * a slot forever without doing anything. Sends never block > SEND_TIMEOUT. */
    set_socket_timeouts(c->sock, LOGIN_TIMEOUT, SEND_TIMEOUT);
    if (handle_login(c) < 0) {                     /* login failed          */
        remove_client(c);
        return NULL;
    }
    set_socket_timeouts(c->sock, 0, SEND_TIMEOUT); /* chatting: no recv limit */

    log_event("%s logged in from %s:%d", c->name, c->ip, c->port);
    snprintf(out, sizeof out,
             "OK Welcome %s! You are in #%s. Type /help for the commands.",
             c->name, c->room);
    send_to(c, out);
    snprintf(out, sizeof out, "* %s joined #%s", c->name, c->room);
    broadcast_room(c->room, out, c);

    for (;;) {                                     /* main chat loop        */
        n = recv_line(c->sock, line, sizeof line);
        if (n < 0)                                 /* disconnected / error  */
            break;
        if (n == 0)                                /* empty line: ignore    */
            continue;
        if (handle_input(c, line))                 /* /quit                 */
            break;
    }

    remove_client(c);
    return NULL;
}

/* ------------------------------------------------------------------------
 * main: sets up the listening socket and accepts clients forever.
 * (Stop the server with Ctrl+C.)
 * ---------------------------------------------------------------------- */
int main(int argc, char *argv[])
{
    int                port = DEFAULT_PORT;
    socket_t           server_sock;
    struct sockaddr_in server_addr;
    int                yes = 1;

    if (argc >= 2) {
        port = atoi(argv[1]);
        if (port < 1 || port > 65535) {
            fprintf(stderr, "Usage: %s [port 1-65535] [access-code]\n", argv[0]);
            return 1;
        }
    }
    if (argc >= 3) {                               /* keep only the hash    */
        use_access_code = 1;
        access_code_hash = hash_string(argv[2]);
    }

    if (net_init() != 0) {
        fprintf(stderr, "Could not initialise the network layer\n");
        return 1;
    }

    /* 1. Create a TCP socket */
    server_sock = socket(PF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server_sock == INVALID_SOCK) {
        net_error("socket() failed");
        return 1;
    }
    /* Allow restarting the server right away on the same port */
    setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);

    /* 2. Assign the port (bind) - accept connections on any interface */
    memset(&server_addr, 0, sizeof server_addr);
    server_addr.sin_family      = AF_INET;
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_port        = htons((unsigned short)port);
    if (bind(server_sock, (struct sockaddr *)&server_addr, sizeof server_addr) < 0) {
        net_error("bind() failed (is the port already in use?)");
        return 1;
    }

    /* 3. Mark the socket as listening */
    if (listen(server_sock, 10) < 0) {
        net_error("listen() failed");
        return 1;
    }
    log_event("Chat server listening on port %d%s", port,
              use_access_code ? " (access code required)" : "");

    /* 4. Accept clients forever, one thread per client */
    for (;;) {
        struct sockaddr_in client_addr;
        addrlen_t          client_len = sizeof client_addr;
        socket_t           client_sock;
        Client            *slot = NULL;
        pthread_t          tid;
        int                i;

        client_sock = accept(server_sock, (struct sockaddr *)&client_addr, &client_len);
        if (client_sock == INVALID_SOCK) {
            net_error("accept() failed");
            continue;                              /* keep the server alive */
        }

        /* look for a free slot in the shared array */
        pthread_mutex_lock(&clients_lock);
        for (i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].state == SLOT_FREE) {
                slot = &clients[i];
                memset(slot, 0, sizeof *slot);
                slot->state = SLOT_CONNECTED;
                slot->sock  = client_sock;
                snprintf(slot->ip, sizeof slot->ip, "%s", inet_ntoa(client_addr.sin_addr));
                slot->port  = ntohs(client_addr.sin_port);
                break;
            }
        }
        pthread_mutex_unlock(&clients_lock);

        if (slot == NULL) {                        /* server is full        */
            socket_t *arg = malloc(sizeof *arg);
            log_event("connection refused: server full");
            if (arg != NULL) {
                *arg = client_sock;
                if (pthread_create(&tid, NULL, refuse_thread, arg) == 0) {
                    pthread_detach(tid);
                    continue;
                }
                free(arg);
            }
            CLOSE_SOCKET(client_sock);             /* could not start thread */
            continue;
        }

        log_event("new connection from %s:%d", slot->ip, slot->port);
        if (pthread_create(&tid, NULL, client_thread, slot) != 0) {
            fprintf(stderr, "pthread_create() failed\n");
            pthread_mutex_lock(&clients_lock);
            CLOSE_SOCKET(slot->sock);
            slot->state = SLOT_FREE;
            pthread_mutex_unlock(&clients_lock);
            continue;
        }
        pthread_detach(tid);   /* the thread cleans up after itself */
    }

    /* never reached (the loop above runs until Ctrl+C) */
    net_cleanup();
    return 0;
}
