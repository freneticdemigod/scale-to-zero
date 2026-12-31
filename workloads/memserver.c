/*
 * memserver: the test workload. A single-threaded HTTP/1.1 keep-alive server
 * holding a known amount of anonymous memory.
 *
 *   GET /                  "ok"
 *   GET /touch?mb=K&rand=R read one word of every page in K MiB, return the sum
 *   GET /slow?ms=N         reply after N ms, other connections keep being served
 *   GET /close             reply, then close the connection from this side
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_CONNS 256
#define IN_CAP 4096
#define OUT_CAP 512
#define MAX_SLOW_MS 600000

struct conn {
    int fd;
    size_t in_len;
    size_t out_len;
    size_t out_off;
    int64_t slow_until; /* 0 = no delayed reply pending */
    int close_after;
    int peer_eof;
    char in[IN_CAP];
    char out[OUT_CAP];
};

static struct conn *conns[MAX_CONNS];
static uint64_t *data;
static size_t data_pages;
static size_t page_size;
static size_t *order; /* shuffled page numbers, for rand=1 */

static int64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint64_t next_random(uint64_t *state)
{
    uint64_t x = *state;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

/*
 * Every word is distinct and non-zero: zero pages are never written to swap,
 * which would make the reclaim numbers meaningless.
 */
static int fill_memory(size_t mb)
{
    size_t bytes = mb << 20;
    size_t words = bytes / sizeof(*data);
    uint64_t state = 0x9e3779b97f4a7c15ULL;
    size_t i;

    data_pages = bytes / page_size;
    if (!data_pages)
        return 0;
    data = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (data == MAP_FAILED)
        return -1;
    for (i = 0; i < words; i++)
        data[i] = next_random(&state);
    order = malloc(data_pages * sizeof(*order));
    if (!order)
        return -1;
    for (i = 0; i < data_pages; i++)
        order[i] = i;
    return 0;
}

/*
 * The sum does not depend on the visiting order, so rand=0 and rand=1 must
 * return the same value for the same mb.
 */
static uint64_t touch(size_t mb, int rand_order)
{
    size_t per_page = page_size / sizeof(*data);
    size_t pages = data_pages;
    uint64_t state = 0x2545f4914f6cdd1dULL;
    uint64_t sum = 0;
    size_t i;

    if (mb < (data_pages * page_size) >> 20)
        pages = (mb << 20) / page_size;
    if (!rand_order) {
        for (i = 0; i < pages; i++)
            sum += data[i * per_page];
        return sum;
    }
    /* Fisher-Yates over the first `pages` entries: each page exactly once. */
    for (i = 0; i < pages; i++)
        order[i] = i;
    for (i = pages; i > 1; i--) {
        size_t j = next_random(&state) % i;
        size_t tmp = order[i - 1];

        order[i - 1] = order[j];
        order[j] = tmp;
    }
    for (i = 0; i < pages; i++)
        sum += data[order[i] * per_page];
    return sum;
}

static long query_long(const char *query, const char *name, long fallback)
{
    size_t len = strlen(name);
    const char *p = query;

    while (p && *p) {
        if (!strncmp(p, name, len) && p[len] == '=') {
            long value = strtol(p + len + 1, NULL, 10);

            return value < 0 ? fallback : value;
        }
        p = strchr(p, '&');
        if (p)
            p++;
    }
    return fallback;
}

static void queue_reply(struct conn *c, const char *status, const char *body)
{
    int n = snprintf(c->out, sizeof(c->out),
                     "HTTP/1.1 %s\r\n"
                     "Content-Type: text/plain\r\n"
                     "Content-Length: %zu\r\n"
                     "%s\r\n%s",
                     status, strlen(body),
                     c->close_after ? "Connection: close\r\n" : "", body);

    c->out_len = (size_t)n;
    c->out_off = 0;
}

/* `req` is one NUL terminated request head. */
static void handle_request(struct conn *c, char *req)
{
    char method[8], target[256], version[16], body[64];
    char *query;

    if (sscanf(req, "%7s %255s %15s", method, target, version) != 3) {
        c->close_after = 1;
        queue_reply(c, "400 Bad Request", "bad request\n");
        return;
    }
    if (!strcmp(version, "HTTP/1.0") || strcasestr(req, "\nConnection: close"))
        c->close_after = 1;
    if (strcmp(method, "GET")) {
        /* A request body would be parsed as the next request. */
        c->close_after = 1;
        queue_reply(c, "405 Method Not Allowed", "GET only\n");
        return;
    }
    query = strchr(target, '?');
    if (query)
        *query++ = '\0';

    if (!strcmp(target, "/")) {
        queue_reply(c, "200 OK", "ok\n");
    } else if (!strcmp(target, "/touch")) {
        long mb = query_long(query, "mb", (long)(data_pages * page_size >> 20));
        long rand_order = query_long(query, "rand", 0);

        snprintf(body, sizeof(body), "%llu\n",
                 (unsigned long long)touch((size_t)mb, rand_order != 0));
        queue_reply(c, "200 OK", body);
    } else if (!strcmp(target, "/slow")) {
        long ms = query_long(query, "ms", 1000);

        if (ms > MAX_SLOW_MS)
            ms = MAX_SLOW_MS;
        c->slow_until = now_ms() + ms;
    } else if (!strcmp(target, "/close")) {
        c->close_after = 1;
        queue_reply(c, "200 OK", "bye\n");
    } else {
        queue_reply(c, "404 Not Found", "not found\n");
    }
}

static void drop_conn(int i)
{
    close(conns[i]->fd);
    free(conns[i]);
    conns[i] = NULL;
}

/*
 * Push the connection as far as it can go without blocking: flush the reply,
 * then start the next buffered request. Returns -1 when the connection is done.
 */
static int advance(struct conn *c)
{
    for (;;) {
        char *end;
        size_t used;

        while (c->out_off < c->out_len) {
            ssize_t n = send(c->fd, c->out + c->out_off,
                             c->out_len - c->out_off, MSG_NOSIGNAL);

            if (n < 0) {
                if (errno == EINTR)
                    continue;
                return errno == EAGAIN ? 0 : -1;
            }
            c->out_off += (size_t)n;
        }
        if (c->out_len) {
            c->out_len = c->out_off = 0;
            if (c->close_after)
                return -1;
        }
        if (c->slow_until)
            return 0;
        end = memmem(c->in, c->in_len, "\r\n\r\n", 4);
        if (!end)
            break;
        end[2] = '\0';
        used = (size_t)(end - c->in) + 4;
        handle_request(c, c->in);
        c->in_len -= used;
        memmove(c->in, c->in + used, c->in_len);
    }
    /* Nothing left to answer and nothing more can complete. */
    if (c->peer_eof || c->in_len == IN_CAP)
        return -1;
    return 0;
}

static int read_conn(struct conn *c)
{
    while (c->in_len < IN_CAP) {
        ssize_t n = recv(c->fd, c->in + c->in_len, IN_CAP - c->in_len, 0);

        if (n > 0) {
            c->in_len += (size_t)n;
        } else if (n == 0) {
            c->peer_eof = 1;
            break;
        } else if (errno != EINTR) {
            if (errno != EAGAIN)
                return -1;
            break;
        }
    }
    return 0;
}

static void accept_conns(int listener)
{
    for (;;) {
        int one = 1;
        int i;
        struct conn *c;
        int fd = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);

        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            if (errno != EAGAIN)
                perror("memserver: accept");
            return;
        }
        for (i = 0; i < MAX_CONNS && conns[i]; i++)
            ;
        c = i < MAX_CONNS ? calloc(1, sizeof(*c)) : NULL;
        if (!c) {
            fprintf(stderr, "memserver: rejecting connection\n");
            close(fd);
            continue;
        }
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        c->fd = fd;
        conns[i] = c;
    }
}

static int listen_on(int port)
{
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons((uint16_t)port),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    int one = 1;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);

    if (fd < 0)
        return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) ||
        listen(fd, 128)) {
        close(fd);
        return -1;
    }
    return fd;
}

static void serve(int listener)
{
    static struct pollfd fds[MAX_CONNS + 1];
    static int slot[MAX_CONNS + 1];

    for (;;) {
        int64_t now = now_ms();
        int64_t wait = -1;
        nfds_t n = 1;
        nfds_t k;
        int i;

        fds[0] = (struct pollfd){ .fd = listener, .events = POLLIN };
        for (i = 0; i < MAX_CONNS; i++) {
            struct conn *c = conns[i];
            short events = 0;

            if (!c)
                continue;
            if (!c->peer_eof && c->in_len < IN_CAP)
                events |= POLLIN;
            if (c->out_off < c->out_len)
                events |= POLLOUT;
            if (c->slow_until) {
                int64_t left = c->slow_until - now;

                if (left < 0)
                    left = 0;
                if (wait < 0 || left < wait)
                    wait = left;
            }
            fds[n] = (struct pollfd){ .fd = c->fd, .events = events };
            slot[n++] = i;
        }

        if (poll(fds, n, (int)wait) < 0) {
            if (errno == EINTR)
                continue;
            perror("memserver: poll");
            exit(1);
        }

        now = now_ms();
        for (k = 1; k < n; k++) {
            struct conn *c = conns[slot[k]];
            short got = fds[k].revents;

            if (got & (POLLERR | POLLHUP | POLLNVAL)) {
                drop_conn(slot[k]);
                continue;
            }
            if ((got & POLLIN) && read_conn(c)) {
                drop_conn(slot[k]);
                continue;
            }
            if (c->slow_until && now >= c->slow_until) {
                c->slow_until = 0;
                queue_reply(c, "200 OK", "slow\n");
                got |= POLLOUT;
            }
            if (got && advance(c))
                drop_conn(slot[k]);
        }
        if (fds[0].revents & POLLIN)
            accept_conns(listener);
    }
}

int main(int argc, char **argv)
{
    static const struct option options[] = {
        { "port", required_argument, NULL, 'p' },
        { "mem", required_argument, NULL, 'm' },
        { NULL, 0, NULL, 0 },
    };
    long port = 0;
    long mb = 64;
    int listener;
    int opt;

    while ((opt = getopt_long(argc, argv, "", options, NULL)) != -1) {
        char *end = NULL;

        if (opt == 'p')
            port = strtol(optarg, &end, 10);
        else if (opt == 'm')
            mb = strtol(optarg, &end, 10);
        if (!end || end == optarg || *end) {
            port = 0;
            break;
        }
    }
    if (port < 1 || port > 65535 || mb < 0 || mb > 1L << 20 || optind != argc) {
        fprintf(stderr, "usage: memserver --port N --mem MB\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    page_size = (size_t)sysconf(_SC_PAGESIZE);
    if (fill_memory((size_t)mb)) {
        perror("memserver: allocate");
        return 1;
    }
    listener = listen_on((int)port);
    if (listener < 0) {
        perror("memserver: listen");
        return 1;
    }
    puts("ready");
    fflush(stdout);
    serve(listener);
}
