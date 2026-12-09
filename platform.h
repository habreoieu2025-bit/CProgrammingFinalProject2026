/*
 * platform.h - Tiny portability layer
 *
 * The class slides show that the Berkeley sockets API (Linux/macOS) and
 * Winsock (Windows) are almost the same, with a few differences:
 *   - Windows uses the type SOCKET, Linux/macOS use a plain int
 *   - Windows closes sockets with closesocket(), Linux/macOS with close()
 *   - Windows needs WSAStartup() before any socket call
 * This header hides those differences so server.c and client.c can be
 * written once and compiled on both systems.
 */
#ifndef PLATFORM_H
#define PLATFORM_H

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    typedef SOCKET socket_t;            /* socket descriptor type            */
    typedef int    addrlen_t;           /* type of the address-length value  */
    #define CLOSE_SOCKET(s) closesocket(s)
    #define INVALID_SOCK    INVALID_SOCKET
    #define SHUTDOWN_BOTH   SD_BOTH
#else
    #include <sys/types.h>
    #include <sys/select.h>
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <signal.h>
    typedef int       socket_t;         /* socket descriptor is an int       */
    typedef socklen_t addrlen_t;
    #define CLOSE_SOCKET(s) close(s)
    #define INVALID_SOCK    (-1)
    #define SHUTDOWN_BOTH   SHUT_RDWR
#endif

#endif /* PLATFORM_H */
