/*
 * client.c - Chat client (TCP)
 *
 * HOW IT WORKS
 *   - main() connects to the server, logs in and then reads what the user
 *     types and sends it to the server.
 *   - A SECOND THREAD (receiver_thread) runs at the same time and prints
 *     every line the server sends. Two threads are needed because
 *     fgets() (keyboard) and recv() (network) both BLOCK; with one thread
 *     you could not receive messages while waiting for the user to type.
 *
 * USAGE:  ./client <server-ip> [port]      e.g.  ./client 192.168.1.13 5100
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "protocol.h"

static socket_t     sock;                 /* connection to the server       */
static volatile int quitting = 0;         /* 1 once the user typed /quit    */

/* ------------------------------------------------------------------------
 * receiver_thread: prints every line sent by the server.
 * When the connection ends it either returns (normal /quit) or ends the
 * program (server went away or refused the login).
 * ---------------------------------------------------------------------- */
static void *receiver_thread(void *arg)
{
    char line[MAX_OUT];
    (void)arg;                                     /* unused parameter      */

    while (recv_line(sock, line, sizeof line) >= 0) {
        printf("\r%s\n", line);
        if (!quitting) {
            printf("> ");                          /* show the prompt again */
        }
        fflush(stdout);
    }

    if (!quitting) {                               /* unexpected end        */
        printf("\r[Disconnected from the server]\n");
        fflush(stdout);
        net_cleanup();
        exit(1);                                   /* failure exit code     */
    }
    return NULL;
}

/* ------------------------------------------------------------------------
 * read_input: shows a prompt and reads one line from the keyboard into
 * buf (without the newline). Lines that are too long are cut and the rest
 * is discarded. Returns the length, or -1 on end of input (Ctrl+D / Ctrl+Z).
 * ---------------------------------------------------------------------- */
static int read_input(const char *prompt, char *buf, size_t size)
{
    size_t len;

    if (prompt != NULL) {
        printf("%s", prompt);
        fflush(stdout);
    }
    if (fgets(buf, (int)size, stdin) == NULL)
        return -1;

    len = strlen(buf);
    if (len > 0 && buf[len - 1] == '\n') {
        buf[--len] = '\0';
    } else {                                       /* no '\n' in the buffer */
        int ch = getchar();
        if (ch != '\n' && ch != EOF) {             /* really too long       */
            while (ch != '\n' && ch != EOF)
                ch = getchar();                    /* throw the rest away   */
            printf("(line too long, it was cut to %d characters)\n", (int)size - 1);
        }                                          /* else: line fit exactly */
    }
    if (len > 0 && buf[len - 1] == '\r')           /* Windows line ending   */
        buf[--len] = '\0';
    return (int)len;
}

/* ------------------------------------------------------------------------
 * main: connects, logs in, starts the receiver thread and sends what the
 * user types.
 * ---------------------------------------------------------------------- */
int main(int argc, char *argv[])
{
    struct sockaddr_in server_addr;
    const char        *ip;
    int                port = DEFAULT_PORT;
    char               name[64], code[64], line[MAX_LINE], login[160];
    pthread_t          receiver;

    if (argc < 2 || argc > 3) {
        fprintf(stderr, "Usage: %s <server-ip> [port]\n", argv[0]);
        return 1;
    }
    ip = (strcmp(argv[1], "localhost") == 0) ? "127.0.0.1" : argv[1];
    if (argc == 3) {
        port = atoi(argv[2]);
        if (port < 1 || port > 65535) {
            fprintf(stderr, "Invalid port number\n");
            return 1;
        }
    }

    /* Check the IP address before trying to connect */
    memset(&server_addr, 0, sizeof server_addr);
    server_addr.sin_family      = AF_INET;
    server_addr.sin_addr.s_addr = inet_addr(ip);
    server_addr.sin_port        = htons((unsigned short)port);
    if (server_addr.sin_addr.s_addr == INADDR_NONE) {
        fprintf(stderr, "'%s' is not a valid IPv4 address\n", ip);
        return 1;
    }

    if (net_init() != 0) {
        fprintf(stderr, "Could not initialise the network layer\n");
        return 1;
    }

    /* 1. Create a TCP socket   2. Connect to the server */
    sock = socket(PF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCK) {
        net_error("socket() failed");
        return 1;
    }
    if (connect(sock, (struct sockaddr *)&server_addr, sizeof server_addr) < 0) {
        net_error("Could not connect to the server");
        CLOSE_SOCKET(sock);
        net_cleanup();
        return 1;
    }
    printf("Connected to %s:%d\n", ip, port);

    /* 3. Log in: ask for a name and (optionally) the server access code.
     *    Only the HASH of the access code is sent, never the text itself.
     *    The name is checked here first: a space in it would break the
     *    LOGIN line and the server would report a misleading error. */
    for (;;) {
        int n = read_input("Username: ", name, sizeof name);
        if (n < 0) {                               /* end of input          */
            CLOSE_SOCKET(sock);
            net_cleanup();
            return 1;
        }
        if (is_valid_name(name, NAME_MAXLEN))
            break;
        printf("Invalid username: use 1-%d letters, digits, _ or - (no spaces).\n",
               NAME_MAXLEN);
    }
    if (read_input("Access code (press Enter if none): ", code, sizeof code) < 0)
        code[0] = '\0';
    snprintf(login, sizeof login, "LOGIN %s %08lx", name,
             (unsigned long)hash_string(code));
    if (send_line(sock, login) < 0) {
        fprintf(stderr, "Could not send the login message\n");
        CLOSE_SOCKET(sock);
        net_cleanup();
        return 1;
    }

    /* 4. Start the thread that prints incoming messages */
    if (pthread_create(&receiver, NULL, receiver_thread, NULL) != 0) {
        fprintf(stderr, "pthread_create() failed\n");
        CLOSE_SOCKET(sock);
        net_cleanup();
        return 1;
    }

    /* 5. Main loop: send everything the user types */
    for (;;) {
        int n = read_input(NULL, line, sizeof line);
        if (n < 0) {                               /* end of input: quit    */
            snprintf(line, sizeof line, "/quit");
            n = 5;
        }
        if (n == 0)
            continue;                              /* ignore empty lines    */
        if (strcmp(line, "/quit") == 0)
            quitting = 1;
        if (send_line(sock, line) < 0) {
            printf("Connection lost.\n");
            quitting = 1;
            break;
        }
        if (quitting)
            break;
    }

    /* 6. Wait for the server's "Goodbye!" and for it to close the connection */
    if (quitting)
        pthread_join(receiver, NULL);
    CLOSE_SOCKET(sock);
    net_cleanup();
    return 0;
}
