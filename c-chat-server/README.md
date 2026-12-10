# Multi-Client TCP Chat Server in C

A multi-threaded chat server and terminal client written in **C for Linux**, using the POSIX sockets API and pthreads. Many clients connect over TCP, pick nicknames, chat in a shared room, send private messages, and see who is online.

The project focuses on systems-programming fundamentals: TCP stream handling, concurrency and synchronization, signal handling, and testing C code with sanitizers.

## What it demonstrates

| Topic | Where |
| --- | --- |
| TCP sockets (`socket`, `bind`, `listen`, `accept`, `connect`, `getaddrinfo`) | `src/server.c`, `src/client.c` |
| One thread per client (`pthread_create`, detached threads) | `client_thread()` in `src/server.c` |
| Mutex-protected shared state and a condition variable for shutdown | `lock`, `all_gone` in `src/server.c` |
| I/O multiplexing with `poll()` | accept loop in the server, stdin + socket in the client |
| TCP is a byte stream: partial reads, partial writes, several messages per packet | line buffer in `client_thread()`, `send_all()` |
| Signal handling (`SIGINT`/`SIGTERM`), `SIGPIPE` avoidance, graceful shutdown | `on_signal()`, `shutdown_clients()` |
| Defensive input handling: nickname validation, over-long lines, client limit | `valid_nick()`, `handle_line()` |
| Send timeouts so one stalled client cannot freeze the room | `SO_SNDTIMEO` |

## Build and run

Requires Linux (Ubuntu, Debian, WSL, etc.), `gcc`, `make` and `python3` (for the tests).

```bash
make                         # builds build/chat_server and build/chat_client

./build/chat_server 5000     # terminal 1: start the server (optional 2nd arg: max clients)
./build/chat_client 127.0.0.1 5000   # terminal 2
./build/chat_client 127.0.0.1 5000   # terminal 3
```

Stop the server with `Ctrl+C`. It tells connected clients, closes every connection, waits for the threads to finish, and exits with status 0.

## Commands

| Input | Effect |
| --- | --- |
| `hello` | Sends a message to everyone else in the room |
| `/nick <name>` | Changes your nickname (1-15 letters, digits or `_`; must be unique) |
| `/who` | Lists everyone online |
| `/msg <name> <text>` | Sends a private message |
| `/quit` | Leaves the chat |

## Example session

```
Welcome, guest2! Commands: /nick <name>, /who, /msg <name> <text>, /quit
* guest2 is now known as alice
* guest1 is now known as bob
[bob] hello alice
Online (2): bob alice
[private from bob] psst
```

## How it works

```
                  +------------------------------+
  client A --TCP--+                              |
  client B --TCP--+  main thread: poll + accept  |
  client C --TCP--+          |                   |
                  |          +--> one thread per client
                  |                  |  recv() -> split into lines -> handle command / broadcast
                  |                  v
                  |      shared client table  (guarded by a mutex)
                  +------------------------------+
```

- **Accept loop:** the main thread waits in `poll()` with a 500 ms timeout so a shutdown signal is noticed quickly, then accepts a connection and gives it a slot in the client table.
- **Per-client thread:** reads bytes, keeps a buffer, and processes only complete lines. This is needed because TCP does not preserve message boundaries.
- **Locking:** the client table is only touched while holding one mutex. Broadcasts also hold it, so a client cannot disappear while it is being written to.
- **Shutdown:** the signal handler only sets an atomic flag. The main thread then sends a notice, calls `shutdown()` on each socket to wake the blocked threads, and waits on a condition variable until they have all exited.

## Tests

The tests start the real server binary and talk to it over TCP (`tests/test_chat.py`, 13 tests): broadcast, private messages, nickname rules, join/leave notices (including an abrupt disconnect), messages split across packets, several messages in one packet, over-long lines, a full server, 25 concurrent clients, bad command-line arguments, and clean shutdown on `SIGINT`.

```bash
make test             # normal build
make test-sanitize    # same tests against an AddressSanitizer + UBSan build
```

You can also run the thread checker:

```bash
gcc -std=gnu11 -O1 -g -pthread -fsanitize=thread -o build/chat_server_tsan src/server.c
SERVER_BIN=build/chat_server_tsan python3 -m unittest discover -s tests
```

ThreadSanitizer found a real bug during development (the shutdown flag was a `volatile` variable shared between a signal handler and several threads). It is now a C11 atomic.

## Limitations and ideas for extension

- No encryption or authentication; messages are plain text.
- One thread per client is simple and fine for hundreds of clients. Thousands would call for `epoll` and a worker pool.
- IPv4 only on the server side.
- Possible next steps: chat rooms, message history, TLS with OpenSSL, an `epoll`-based version for comparison.

## Project layout

```
src/server.c        chat server
src/client.c        terminal client
tests/test_chat.py  end-to-end tests
Makefile            build, test and sanitizer targets
.github/workflows/  continuous integration (build + tests on every push)
```
