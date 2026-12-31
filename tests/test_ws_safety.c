/* Focused host regressions for ws_connect cleanup and request bounds. */
#define ORBISRPC_SDK_PAYLOAD 1
#include "../orbisrpc/ws.c"
#include "../orbisrpc/netresolve.h"
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>

struct tls_ctx { int unused; };
static struct tls_ctx fake_tls;
static int writes;
int64_t orbis_mono_s(void) { return 0; }
int daemon_stop_requested(void) { return 0; }
void log_msg(const char *fmt, ...) { (void)fmt; }
int log_is_debug(void) { return 0; }
tls_ctx_t *tls_start(int fd, const char *host) { (void)fd; (void)host; return (tls_ctx_t *)&fake_tls; }
tls_ctx_t *tls_start_timeout(int fd, const char *host, int timeout_s) { (void)timeout_s; return tls_start(fd, host); }
void tls_free(tls_ctx_t *t) { (void)t; }
int tls_write(tls_ctx_t *t, const void *buf, size_t len) { (void)t; (void)buf; writes++; return (int)len; }
int tls_write_deadline(tls_ctx_t *t, const void *buf, size_t len, int64_t dl) { (void)dl; return tls_write(t, buf, len); }
static unsigned char *g_rx;
static size_t g_rx_len, g_rx_off, g_rx_chunk;
int tls_read(tls_ctx_t *t, void *buf, size_t cap) {
    (void)t;
    if(!g_rx || g_rx_off >= g_rx_len) return 0;
    size_t n = g_rx_len - g_rx_off;
    if(n > cap) n = cap;
    if(g_rx_chunk && n > g_rx_chunk) n = g_rx_chunk;
    memcpy(buf, g_rx + g_rx_off, n);
    g_rx_off += n;
    return (int)n;
}

static int listen_local(uint16_t *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7f000001u);
    assert(bind(fd, (struct sockaddr *)&a, sizeof a) == 0);
    assert(listen(fd, 1) == 0);
    socklen_t n = sizeof a;
    assert(getsockname(fd, (struct sockaddr *)&a, &n) == 0);
    *port = ntohs(a.sin_port);
    return fd;
}

static size_t put_frame(unsigned char *out, size_t pos, int fin, int op,
                        const unsigned char *p, size_t n) {
    out[pos++] = (unsigned char)((fin ? 0x80 : 0) | op);
    if(n < 126) {
        out[pos++] = (unsigned char)n;
    } else if(n <= 0xffff) {
        out[pos++] = 126;
        out[pos++] = (unsigned char)(n >> 8);
        out[pos++] = (unsigned char)(n & 0xff);
    } else {
        out[pos++] = 127;
        for(int i = 7; i >= 0; i--) out[pos++] = (unsigned char)(n >> (i * 8));
    }
    memcpy(out + pos, p, n);
    return pos + n;
}

static void reset_ws(ws_t *w) {
    if(w->rbuf) free(w->rbuf);
    ws_frag_reset(&w->fragments);
    memset(w, 0, sizeof *w);
    w->connected = 1;
    w->rcap = WS_RBUF_MIN;
    w->rbuf = (unsigned char *)malloc(w->rcap);
    assert(w->rbuf);
    w->fd = -1; w->sock = -1;
    w->tls = (void *)&fake_tls;
}

static size_t build_ready_payload(char *pl, size_t pad) {
    size_t l = 0;
    l += (size_t)sprintf(pl + l, "{\"t\":\"READY\",\"s\":1,\"op\":0,\"d\":{\"pad\":\"");
    memset(pl + l, 'A', pad);
    l += pad;
    l += (size_t)sprintf(pl + l,
        "\",\"auth_token\":\"fragtok\",\"qos_token\":\"ZGVy\"}}");
    return l;
}

/* Drive ws_recv_frame until the streamed message completes. Asserts that an
 * envelope was reported exactly once (plus tails returning 0/-3). */
static int drive_stream(ws_t *w) {
    char buf[2048];
    int reports = 0;
    for(int i = 0; i < 2000; i++) {
        int op = 0, fin = 0;
        int r = ws_recv_frame(w, buf, sizeof buf, &op, &fin);
        assert(r != -1 && r != -2);
        if(r > 0) {
            assert(op == 1);
            assert(strstr(buf, "\"t\":\"READY\"") != NULL);
            reports++;
        }
        if(w->env_active == 0 && w->skip_left == 0 && w->frag_stream == 0 &&
           g_rx_off >= g_rx_len)
            break;
    }
    assert(w->env_active == 0 && w->skip_left == 0 && w->frag_stream == 0);
    return reports;
}

static void test_fragmented_messages(void) {
    ws_t w;
    memset(&w, 0, sizeof w);
    g_rx_chunk = 0;

    /* Small fragmented message: buffered + reassembled, full JSON returned,
     * READY credentials captured from the reassembled message. */
    {
        unsigned char *rx = (unsigned char *)malloc(4096);
        const char *p1 = "{\"t\":\"READY\",\"s\":7,\"op\":0,\"d\":{\"auth_";
        const char *p2 = "token\":\"smalltok\",\"qos_token\":\"cW9z\"}}";
        size_t n = put_frame(rx, 0, 0, 1, (const unsigned char *)p1, strlen(p1));
        n = put_frame(rx, n, 1, 0, (const unsigned char *)p2, strlen(p2));
        reset_ws(&w);
        g_rx = rx; g_rx_len = n; g_rx_off = 0;
        char buf[2048]; int op = 0, fin = 0;
        int r = ws_recv_frame(&w, buf, sizeof buf, &op, &fin);
        assert(r > 0 && op == 1 && fin == 1);
        assert(strstr(buf, "\"t\":\"READY\"") != NULL);
        assert(!strcmp(w.rotated_token, "smalltok"));
        assert(!strcmp(w.rotated_qos, "cW9z"));
        free(rx);
    }

    /* Oversized fragmented READY (3 fragments, padded past WS_BODY_MAX):
     * switches to streaming, reports the envelope early, keeps scanning the
     * remaining fragments for auth_token/qos_token. Byte-dribbled in 4 KB
     * TLS reads so partial headers/payloads exercise the drain path. */
    {
        char *pl = (char *)malloc(100000);
        size_t plen = build_ready_payload(pl, 70000);
        assert(plen > WS_BODY_MAX);
        unsigned char *rx = (unsigned char *)malloc(plen + 256);
        size_t a = 40000, b = 30000;
        size_t n = put_frame(rx, 0, 0, 1, (const unsigned char *)pl, a);
        n = put_frame(rx, n, 0, 0, (const unsigned char *)pl + a, b);
        n = put_frame(rx, n, 1, 0, (const unsigned char *)pl + a + b, plen - a - b);
        reset_ws(&w);
        g_rx = rx; g_rx_len = n; g_rx_off = 0; g_rx_chunk = 4096;
        int reports = drive_stream(&w);
        assert(reports == 1);
        assert(!strcmp(w.rotated_token, "fragtok"));
        assert(!strcmp(w.rotated_qos, "ZGVy"));
        free(rx); free(pl);
    }

    /* Two fragments where the second is final: switch happens on the final
     * frame and the envelope is returned directly (fin=1, op=1). */
    {
        char *pl = (char *)malloc(100000);
        size_t plen = build_ready_payload(pl, 70000);
        unsigned char *rx = (unsigned char *)malloc(plen + 256);
        size_t a = 40000;
        size_t n = put_frame(rx, 0, 0, 1, (const unsigned char *)pl, a);
        n = put_frame(rx, n, 1, 0, (const unsigned char *)pl + a, plen - a);
        reset_ws(&w);
        g_rx = rx; g_rx_len = n; g_rx_off = 0; g_rx_chunk = 0;
        char buf[2048]; int op = 0, fin = 0;
        int got = 0;
        for(int i = 0; i < 200; i++) {
            int r = ws_recv_frame(&w, buf, sizeof buf, &op, &fin);
            assert(r != -1 && r != -2);
            if(r > 0) {
                got++;
                assert(op == 1 && fin == 1);
                assert(strstr(buf, "\"t\":\"READY\"") != NULL);
            }
            if(w.env_active == 0 && w.skip_left == 0 && w.frag_stream == 0 &&
               g_rx_off >= g_rx_len)
                break;
        }
        assert(got == 1);
        assert(!strcmp(w.rotated_token, "fragtok"));
        assert(!strcmp(w.rotated_qos, "ZGVy"));
        free(rx); free(pl);
    }

    /* Single oversized final frame (unfragmented, > WS_BODY_MAX): streamed
     * envelope, tokens captured, no buffering past the cap. */
    {
        char *pl = (char *)malloc(100000);
        size_t plen = build_ready_payload(pl, 70000);
        unsigned char *rx = (unsigned char *)malloc(plen + 64);
        size_t n = put_frame(rx, 0, 1, 1, (const unsigned char *)pl, plen);
        reset_ws(&w);
        g_rx = rx; g_rx_len = n; g_rx_off = 0; g_rx_chunk = 3000;
        int reports = drive_stream(&w);
        assert(reports == 1);
        assert(!strcmp(w.rotated_token, "fragtok"));
        assert(!strcmp(w.rotated_qos, "ZGVy"));
        assert(w.rcap <= 131072); /* never grew to megabytes */
        free(rx); free(pl);
    }

    ws_frag_reset(&w.fragments);
    free(w.rbuf);
    g_rx = NULL; g_rx_len = g_rx_off = 0;
}

int main(void) {
    int saved_stdin = dup(STDIN_FILENO);
    close(STDIN_FILENO);
    ws_t w;
    (void)ws_connect(&w, "127.0.0.1", 1, "/", "key");
    assert(fcntl(STDIN_FILENO, F_GETFD) == -1 && errno == EBADF);
    assert(w.fd == -1 && w.sock == -1);
    if(saved_stdin >= 0) { assert(dup2(saved_stdin, STDIN_FILENO) == STDIN_FILENO); close(saved_stdin); }

    uint16_t port;
    int server = listen_local(&port);
    char resource[1900];
    memset(resource, 'x', sizeof resource - 1);
    resource[sizeof resource - 1] = 0;
    writes = 0;
    assert(ws_connect(&w, "127.0.0.1", port, resource, "key") < 0);
    assert(writes == 0);
    assert(w.fd == -1 && w.sock == -1);
    close(server);

    test_fragmented_messages();

    /* Candidate hygiene: router/captive-portal DNS answers are not dialable
     * public endpoints; real public IPv4 addresses are kept. */
    {
        struct in_addr a;
        assert(inet_pton(AF_INET, "10.0.0.1", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "192.168.1.1", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "127.0.0.1", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "0.0.0.0", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "100.64.0.1", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "169.254.1.1", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "172.16.0.1", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "192.0.2.1", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "198.18.0.1", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "198.51.100.1", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "203.0.113.1", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "224.0.0.1", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "255.255.255.255", &a) == 1 && !netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "162.159.133.234", &a) == 1 && netresolve_is_public(&a));
        assert(inet_pton(AF_INET, "185.199.108.133", &a) == 1 && netresolve_is_public(&a));
        netresolve_invalidate("gateway.discord.gg");
        assert(netresolve_ipv4("127.0.0.1", &a, 1) == 1);
        /* Invalid label: rejected locally before any socket is opened. */
        assert(netresolve_ipv4("bad..host", &a, 1) == 0);
    }
    return 0;
}
