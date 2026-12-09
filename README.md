# C Chat Server & Client (Final Project 2026)

A multi-user text chat written in C using TCP sockets and threads.
One **server** accepts many **clients**. Users can chat in group rooms or send private messages.
Works on Linux/macOS and Windows (the same source code, via `platform.h`).

## Files

| File         | Purpose                                                              |
|--------------|----------------------------------------------------------------------|
| `server.c`   | The chat server (one thread per connected client)                    |
| `client.c`   | The chat client (one thread to type, one thread to print messages)   |
| `protocol.c/.h` | Shared helpers: send/receive whole lines, name checks, hashing    |
| `platform.h` | Hides the differences between Linux/macOS sockets and Windows Winsock |

## Requirements

- A C compiler (`gcc` or `clang`)
- POSIX threads (`pthread`) - included on Linux/macOS
- **Windows:** MinGW-w64 with pthreads (e.g. MSYS2). Plain MSVC is not supported because of `pthread.h`.

## Build

### Linux / macOS

```bash
gcc -Wall -Wextra -o server server.c protocol.c -lpthread
gcc -Wall -Wextra -o client client.c protocol.c -lpthread
```

### Windows (MinGW / MSYS2)

```bash
gcc -Wall -Wextra -o server.exe server.c protocol.c -lws2_32 -lpthread
gcc -Wall -Wextra -o client.exe client.c protocol.c -lws2_32 -lpthread
```

## Run

### 1. Start the server

```bash
./server [port] [access-code]
```

- `port` - optional, default `5100`
- `access-code` - optional; if given, every client must type the same code to log in

Examples:

```bash
./server                 # port 5100, no access code
./server 6000            # port 6000, no access code
./server 6000 mysecret   # port 6000, access code "mysecret"
```

Stop the server with `Ctrl+C`.

### 2. Start one or more clients (in other terminals / computers)

```bash
./client <server-ip> [port]
```

Examples:

```bash
./client localhost            # same computer, default port
./client 192.168.1.13 6000    # another computer on the network, port 6000
```

The client asks for:

1. **Username** - 1 to 15 letters, digits, `_` or `-` (no spaces). Names are not case-sensitive.
2. **Access code** - type the server's code, or just press Enter if the server has none.

### Quick test on one computer

Open three terminals:

```bash
# Terminal 1
./server 5100 hello

# Terminal 2
./client localhost        # username: alice   code: hello

# Terminal 3
./client localhost        # username: bob     code: hello
```

Type a message in one client and it appears in the other.

## Chat commands

| Command               | What it does                                   |
|-----------------------|------------------------------------------------|
| *(any text)*          | Send a message to everyone in your current room |
| `/msg <user> <text>`  | Send a private message to one user             |
| `/join <room>`        | Join (or create) a room, e.g. `/join lab`      |
| `/leave`              | Go back to the `#general` room                 |
| `/rooms`              | List the active rooms                          |
| `/users`              | List the users in your current room            |
| `/who`                | List everybody online                          |
| `/help`               | Show the command list                          |
| `/quit`               | Disconnect                                     |

Everyone starts in `#general`. A room exists as long as someone is in it.

## Limits and behaviour

- Up to **50** users at once; extra clients get "Server is full".
- A new client has **30 seconds** to log in, otherwise the server disconnects it.
- Messages are cut at 511 characters.
- A client that stops reading messages for more than 5 seconds is disconnected so it cannot freeze the server.
- Usernames are unique (ignoring upper/lower case).

## Troubleshooting

| Problem | Likely cause / fix |
|---------|--------------------|
| `bind() failed (is the port already in use?)` | Another program (or an old server) uses that port. Pick another: `./server 6001` |
| `Could not connect to the server` | Wrong IP/port, server not running, or a firewall is blocking the port |
| `ERR Wrong access code` | The code differs from the one given to the server (it is case-sensitive) |
| `ERR That username is already in use` | Someone online already has that name; choose another |
| Clients on other computers cannot connect | Use the server machine's LAN IP (not `localhost`) and allow the port through its firewall |
| Windows: `undefined reference to WSAStartup` | Add `-lws2_32` when compiling |

## Security note

The access code is never sent as plain text; its **djb2 hash** is sent instead. djb2 is a simple
teaching hash, **not** cryptographically secure, and traffic is not encrypted. Do not use this
for real private conversations.
