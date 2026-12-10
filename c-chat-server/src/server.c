/*
 * server.c - multi-client TCP chat server (Linux, POSIX threads).
 *
 * Design:
 *   - The main thread listens and accepts connections with poll(), so it can
 *     notice a shutdown signal within 500 ms.
 *   - Each client is served by its own detached thread.
 *   - The shared client table is protected by one mutex. A condition variable
 *     lets the main thread wait for all client threads to finish on shutdown.
 *   - Input is line based. TCP is a byte stream, so each thread keeps a
 *     per-connection buffer and only processes complete lines.
 *
 * Usage: chat_server [port] [max_clients]
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_PORT 5000
#define HARD_MAX_CLIENTS 256
#define DEFAULT_MAX_CLIENTS 64
#define NICK_MAX 16
#define LINE_MAX_LEN 512
#define SEND_TIMEOUT_SEC 2
#define SHUTDOWN_WAIT_SEC 3

typedef struct {
    int fd;
    int active;
    char nick[NICK_MAX];
} client_t;

static client_t clients[HARD_MAX_CLIENTS];
static int max_clients = DEFAULT_MAX_CLIENTS;
static int client_count = 0;
static unsigned guest_counter = 0;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t all_gone = PTHREAD_COND_INITIALIZER;
static atomic_int running = 1; /* written by a signal handler, read by every thread */

/* ------------------------------------------------------------------ helpers */

/* Send the whole buffer, handling partial writes. Returns 0 or -1. */
static int send_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1; /* includes EAGAIN from the send timeout */
        }
        off += (size_t)n;
    }
    return 0;
}

static int send_fmt(int fd, const char *fmt, ...)
{
    char buf[LINE_MAX_LEN + NICK_MAX + 64];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return -1;
    if ((size_t)n >= sizeof(buf))
        n = (int)sizeof(buf) - 1;
    return send_all(fd, buf, (size_t)n);
}

/* Caller must hold `lock`. Sends to every active client except `except`. */
static void broadcast_locked(int except, const char *fmt, ...)
{
    char buf[LINE_MAX_LEN + NICK_MAX + 64];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(buf))
        n = (int)sizeof(buf) - 1;
    for (int i = 0; i < max_clients; i++) {
        if (clients[i].active && i != except)
            (void)send_all(clients[i].fd, buf, (size_t)n); /* failures handled by that client's thread */
    }
}

static int valid_nick(const char *nick)
{
    size_t len = strlen(nick);
    if (len < 1 || len >= NICK_MAX)
        return 0;
    for (size_t i = 0; i < len; i++) {
        if (!isalnum((unsigned char)nick[i]) && nick[i] != '_')
            return 0;
    }
    return 1;
}

/* Caller must hold `lock`. Returns the index using `nick`, or -1. */
static int find_nick_locked(const char *nick)
{
    for (int i = 0; i < max_clients; i++) {
        if (clients[i].active && strcmp(clients[i].nick, nick) == 0)
            return i;
    }
    return -1;
}

static void remove_client(int idx, int announce)
{
    pthread_mutex_lock(&lock);
    if (clients[idx].active) {
        char nick[NICK_MAX];
        snprintf(nick, sizeof(nick), "%s", clients[idx].nick);
        close(clients[idx].fd);
        clients[idx].active = 0;
        client_count--;
        if (announce)
            broadcast_locked(-1, "* %s left\n", nick);
        if (client_count == 0)
            pthread_cond_broadcast(&all_gone);
    }
    pthread_mutex_unlock(&lock);
}

/* ----------------------------------------------------------------- commands */

static void cmd_who(int idx)
{
    char list[HARD_MAX_CLIENTS * (NICK_MAX + 1) + 32];
    size_t off = 0;
    int fd;

    pthread_mutex_lock(&lock);
    fd = clients[idx].fd;
    off += (size_t)snprintf(list + off, sizeof(list) - off, "Online (%d):", client_count);
    for (int i = 0; i < max_clients; i++) {
        if (clients[i].active && off < sizeof(list))
            off += (size_t)snprintf(list + off, sizeof(list) - off, " %s", clients[i].nick);
    }
    pthread_mutex_unlock(&lock);

    if (off >= sizeof(list))
        off = sizeof(list) - 2;
    list[off++] = '\n';
    (void)send_all(fd, list, off);
}

static void cmd_nick(int idx, const char *arg)
{
    int fd;
    char old[NICK_MAX];

    pthread_mutex_lock(&lock);
    fd = clients[idx].fd;
    pthread_mutex_unlock(&lock);

    if (!valid_nick(arg)) {
        (void)send_fmt(fd, "Invalid nickname. Use 1-%d letters, digits or underscores.\n", NICK_MAX - 1);
        return;
    }

    pthread_mutex_lock(&lock);
    int owner = find_nick_locked(arg);
    if (owner != -1 && owner != idx) {
        pthread_mutex_unlock(&lock);
        (void)send_fmt(fd, "Nickname '%s' is already taken.\n", arg);
        return;
    }
    snprintf(old, sizeof(old), "%s", clients[idx].nick);
    snprintf(clients[idx].nick, sizeof(clients[idx].nick), "%s", arg);
    broadcast_locked(-1, "* %s is now known as %s\n", old, arg);
    pthread_mutex_unlock(&lock);
}

static void cmd_msg(int idx, char *arg)
{
    char *text = strchr(arg, ' ');
    int fd;
    char from[NICK_MAX];

    pthread_mutex_lock(&lock);
    fd = clients[idx].fd;
    snprintf(from, sizeof(from), "%s", clients[idx].nick);
    pthread_mutex_unlock(&lock);

    if (text == NULL) {
        (void)send_fmt(fd, "Usage: /msg <nick> <text>\n");
        return;
    }
    *text++ = '\0';
    while (*text == ' ')
        text++;
    if (*text == '\0') {
        (void)send_fmt(fd, "Usage: /msg <nick> <text>\n");
        return;
    }

    pthread_mutex_lock(&lock);
    int target = find_nick_locked(arg);
    if (target == -1) {
        pthread_mutex_unlock(&lock);
        (void)send_fmt(fd, "No such user: %s\n", arg);
        return;
    }
    (void)send_fmt(clients[target].fd, "[private from %s] %s\n", from, text);
    pthread_mutex_unlock(&lock);
    (void)send_fmt(fd, "[private to %s] %s\n", arg, text);
}

/* Returns 1 to keep the connection open, 0 to close it. */
static int handle_line(int idx, char *line)
{
    int fd;
    char nick[NICK_MAX];

    if (line[0] == '\0')
        return 1;

    if (line[0] == '/') {
        if (strcmp(line, "/quit") == 0)
            return 0;
        if (strcmp(line, "/who") == 0) {
            cmd_who(idx);
            return 1;
        }
        if (strncmp(line, "/nick ", 6) == 0) {
            cmd_nick(idx, line + 6);
            return 1;
        }
        if (strncmp(line, "/msg ", 5) == 0) {
            cmd_msg(idx, line + 5);
            return 1;
        }
        pthread_mutex_lock(&lock);
        fd = clients[idx].fd;
        pthread_mutex_unlock(&lock);
        (void)send_fmt(fd, "Unknown command. Try /nick, /who, /msg or /quit.\n");
        return 1;
    }

    pthread_mutex_lock(&lock);
    snprintf(nick, sizeof(nick), "%s", clients[idx].nick);
    broadcast_locked(idx, "[%s] %s\n", nick, line);
    pthread_mutex_unlock(&lock);
    return 1;
}

/* ------------------------------------------------------------ client thread */

static void *client_thread(void *arg)
{
    int idx = (int)(intptr_t)arg;
    int fd;
    char nick[NICK_MAX];
    char buf[LINE_MAX_LEN + 1];
    size_t len = 0;
    int keep = 1;
    int discarding = 0; /* 1 while skipping the rest of an over-long line */

    pthread_mutex_lock(&lock);
    fd = clients[idx].fd;
    snprintf(nick, sizeof(nick), "%s", clients[idx].nick);
    broadcast_locked(idx, "* %s joined\n", nick);
    pthread_mutex_unlock(&lock);

    (void)send_fmt(fd, "Welcome, %s! Commands: /nick <name>, /who, /msg <name> <text>, /quit\n", nick);

    while (keep && atomic_load(&running)) {
        ssize_t n = recv(fd, buf + len, sizeof(buf) - 1 - len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break; /* peer closed the connection */
        len += (size_t)n;
        buf[len] = '\0';

        char *start = buf;
        char *nl;
        while (keep && (nl = memchr(start, '\n', (size_t)(buf + len - start))) != NULL) {
            *nl = '\0';
            if (discarding) {
                discarding = 0; /* this was the tail of an over-long line: drop it */
            } else {
                if (nl > start && nl[-1] == '\r')
                    nl[-1] = '\0';
                keep = handle_line(idx, start);
            }
            start = nl + 1;
        }

        if (discarding) {
            len = 0; /* still inside an over-long line: drop what is buffered */
        } else {
            size_t remaining = (size_t)(buf + len - start);
            memmove(buf, start, remaining);
            len = remaining;
            if (len == sizeof(buf) - 1) { /* no newline and the buffer is full */
                (void)send_fmt(fd, "Line too long (max %d characters), discarded.\n", LINE_MAX_LEN - 1);
                discarding = 1; /* skip everything up to the next newline */
                len = 0;
            }
        }
    }

    remove_client(idx, 1);
    return NULL;
}

/* ------------------------------------------------------------------- server */

static void on_signal(int sig)
{
    (void)sig;
    int saved_errno = errno; /* a handler must not clobber errno of the interrupted code */
    atomic_store(&running, 0); /* lock-free atomic store: safe in a signal handler */
    errno = saved_errno;
}

static int create_listener(int port)
{
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("socket");
        return -1;
    }
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(srv);
        return -1;
    }
    if (listen(srv, 16) < 0) {
        perror("listen");
        close(srv);
        return -1;
    }
    return srv;
}

static void shutdown_clients(void)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += SHUTDOWN_WAIT_SEC;

    pthread_mutex_lock(&lock);
    for (int i = 0; i < max_clients; i++) {
        if (clients[i].active) {
            (void)send_fmt(clients[i].fd, "Server is shutting down.\n");
            shutdown(clients[i].fd, SHUT_RDWR); /* wakes the thread blocked in recv() */
        }
    }
    while (client_count > 0) {
        if (pthread_cond_timedwait(&all_gone, &lock, &deadline) != 0)
            break; /* timed out; exit anyway */
    }
    pthread_mutex_unlock(&lock);
}

int main(int argc, char **argv)
{
    int port = DEFAULT_PORT;

    if (argc > 1) {
        port = atoi(argv[1]);
        if (port < 1 || port > 65535) {
            fprintf(stderr, "Usage: %s [port] [max_clients]\n", argv[0]);
            return 2;
        }
    }
    if (argc > 2) {
        max_clients = atoi(argv[2]);
        if (max_clients < 1 || max_clients > HARD_MAX_CLIENTS) {
            fprintf(stderr, "max_clients must be 1-%d\n", HARD_MAX_CLIENTS);
            return 2;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal; /* no SA_RESTART, so poll() returns EINTR */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int srv = create_listener(port);
    if (srv < 0)
        return 1;
    printf("Chat server listening on port %d (max %d clients)\n", port, max_clients);
    fflush(stdout);

    while (atomic_load(&running)) {
        struct pollfd p = {.fd = srv, .events = POLLIN, .revents = 0};
        int ready = poll(&p, 1, 500);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            break;
        }
        if (ready == 0)
            continue;

        int fd = accept(srv, NULL, NULL);
        if (fd < 0) {
            if (errno != EINTR && errno != ECONNABORTED)
                perror("accept");
            continue;
        }

        struct timeval tv = {.tv_sec = SEND_TIMEOUT_SEC, .tv_usec = 0};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)); /* a stalled client cannot block broadcasts forever */

        pthread_mutex_lock(&lock);
        int idx = -1;
        for (int i = 0; i < max_clients && client_count < max_clients; i++) {
            if (!clients[i].active) {
                idx = i;
                break;
            }
        }
        if (idx == -1) {
            pthread_mutex_unlock(&lock);
            (void)send_fmt(fd, "Server is full, try again later.\n");
            close(fd);
            continue;
        }
        clients[idx].fd = fd;
        clients[idx].active = 1;
        do {
            snprintf(clients[idx].nick, sizeof(clients[idx].nick), "guest%u", ++guest_counter);
        } while (find_nick_locked(clients[idx].nick) != idx);
        client_count++;
        pthread_mutex_unlock(&lock);

        pthread_t tid;
        if (pthread_create(&tid, NULL, client_thread, (void *)(intptr_t)idx) != 0) {
            fprintf(stderr, "pthread_create failed\n");
            remove_client(idx, 0);
            continue;
        }
        pthread_detach(tid);
    }

    printf("Shutting down...\n");
    shutdown_clients();
    close(srv);
    printf("Server stopped.\n");
    return 0;
}
