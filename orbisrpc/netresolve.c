/* netresolve.c - see netresolve.h.
 *
 * Resolution order (cheapest/safest first):
 *   1. IPv4 literal: use verbatim (tests, explicit overrides).
 *   2. Small per-process cache keyed by normalized hostname, with TTL.
 *   3. System getaddrinfo(); keep only public IPv4 answers.
 *   4. Bounded parallel UDP DNS A query to public resolvers
 *      (Cloudflare / Google / Quad9 / OpenDNS).
 *   5. Same query over TCP/53 when UDP/53 is filtered.
 *   6. DNS-over-HTTPS to dns.google (8.8.8.8) and dns.quad9.net (9.9.9.9)
 *      when outbound port 53 is blocked entirely (SDK build).
 *   7. Hardcoded anycast fallbacks for Discord / raw GitHub hosts.
 *
 * On a total connection failure both connect helpers invalidate the cached
 * answer and perform one fresh resolution, merging every available source so
 * a stale or poisoned address cannot pin a host until reboot.
 */
#include "netresolve.h"
#include "log.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <poll.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <time.h>
#ifdef ORBISRPC_SDK_PAYLOAD
#include "clock.h"
#endif

#define CACHE_N 16
#define CACHE_HOST_MAX 256
#define CACHE_TTL_S 300
#define UDP_TOTAL_TIMEOUT_S 2
#define UDP_GATHER_MS 250
#define TCP_QUERY_TIMEOUT_S 2
#define DOH_QUERY_TIMEOUT_S 5
#define CONNECT_RACE_MAX 12
#define CONNECT_TIMEOUT_MAX_S 30
#define DOH_BODY_MAX 8192
#define FAIL_N 32
#define FAIL_TTL_S 120

struct cache_entry {
    char host[CACHE_HOST_MAX];
    struct in_addr ip[NETRESOLVE_MAX_CANDIDATES];
    int n;
    int used;
    int64_t expires;
};
static struct cache_entry s_cache[CACHE_N];
static struct { char host[CACHE_HOST_MAX]; unsigned rot; int used; } s_rot[CACHE_N];
/* Recently failed edge IPs per host. Kept across cache invalidation so a
 * dead edge is deprioritised on the next attempt instead of retried first. */
static struct { char host[CACHE_HOST_MAX]; struct in_addr ip; int64_t expires; } s_fail[FAIL_N];
static unsigned s_cache_next = 0;
static unsigned s_query_seq = 0;

static const char *const PUBLIC_RESOLVERS[] = {
    "1.1.1.1", "8.8.8.8", "9.9.9.9",
    "1.0.0.1", "8.8.4.4", "9.9.9.10",
    "208.67.222.222", "208.67.220.220"
};

static int64_t mono_s(void){
#ifdef ORBISRPC_SDK_PAYLOAD
    return orbis_mono_s();
#else
    return (int64_t)time(NULL);
#endif
}

static int64_t mono_ms(void){
    struct timespec ts;
#if defined(CLOCK_MONOTONIC)
    if(clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
#ifdef ORBISRPC_SDK_PAYLOAD
    return orbis_mono_s() * 1000;
#else
    return (int64_t)time(NULL) * 1000;
#endif
}

int netresolve_is_public(const struct in_addr *a){
    if(!a) return 0;
    const unsigned char *b = (const unsigned char *)&a->s_addr;
    if(b[0] == 0 || b[0] == 10 || b[0] == 127 || b[0] >= 224) return 0;
    if(b[0] == 100 && b[1] >= 64 && b[1] <= 127) return 0;      /* CGNAT */
    if(b[0] == 169 && b[1] == 254) return 0;                    /* link-local */
    if(b[0] == 172 && b[1] >= 16 && b[1] <= 31) return 0;
    if(b[0] == 192 && b[1] == 0 && (b[2] == 0 || b[2] == 2)) return 0;
    if(b[0] == 192 && b[1] == 168) return 0;
    if(b[0] == 198 && (b[1] == 18 || b[1] == 19)) return 0;     /* benchmark */
    if(b[0] == 198 && b[1] == 51 && b[2] == 100) return 0;      /* TEST-NET-2 */
    if(b[0] == 203 && b[1] == 0 && b[2] == 113) return 0;       /* TEST-NET-3 */
    return 1;
}

static int normalize_host(const char *in, char *out, size_t cap){
    if(!in || !in[0] || !out || cap < 2) return -1;
    size_t n = strlen(in);
    while(n > 0 && in[n - 1] == '.') n--;       /* FQDN trailing dot */
    if(n == 0 || n >= cap) return -1;
    size_t label = 0;
    for(size_t i = 0; i < n; i++){
        char c = in[i];
        if(c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
        if(!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
             c == '-' || c == '_' || c == '.'))
            return -1;
        if(c == '.'){
            if(label == 0 || label > 63) return -1;
            label = 0;
        } else {
            label++;
        }
        out[i] = c;
    }
    if(label == 0 || label > 63) return -1;
    out[n] = 0;
    return 0;
}

static void fail_mark(const char *host, const struct in_addr *ip){
    if(!host || !ip) return;
    int64_t now = mono_s();
    int free_slot = -1;
    for(int i = 0; i < FAIL_N; i++){
        if(s_fail[i].expires <= now){
            if(free_slot < 0) free_slot = i;
            continue;
        }
        if(s_fail[i].ip.s_addr == ip->s_addr && !strcmp(s_fail[i].host, host)){
            s_fail[i].expires = now + FAIL_TTL_S;
            return;
        }
    }
    int slot = free_slot;
    if(slot < 0){
        slot = 0;
        for(int i = 1; i < FAIL_N; i++)
            if(s_fail[i].expires < s_fail[slot].expires) slot = i;
    }
    snprintf(s_fail[slot].host, sizeof s_fail[slot].host, "%s", host);
    s_fail[slot].ip = *ip;
    s_fail[slot].expires = now + FAIL_TTL_S;
}

static int fail_is(const char *host, const struct in_addr *ip){
    int64_t now = mono_s();
    for(int i = 0; i < FAIL_N; i++){
        if(s_fail[i].expires <= now) continue;
        if(s_fail[i].ip.s_addr == ip->s_addr && !strcmp(s_fail[i].host, host))
            return 1;
    }
    return 0;
}

static void fail_clear(const char *host, const struct in_addr *ip){
    for(int i = 0; i < FAIL_N; i++){
        if(s_fail[i].expires > 0 && s_fail[i].ip.s_addr == ip->s_addr &&
           !strcmp(s_fail[i].host, host)){
            s_fail[i].expires = 0;
        }
    }
}

static int add_ip(struct in_addr *out, int *count, int max,
                  const struct in_addr *ip){
    for(int i = 0; i < *count; i++)
        if(out[i].s_addr == ip->s_addr) return 0;
    if(*count >= max) return 0;
    out[(*count)++] = *ip;
    return 1;
}

static struct cache_entry *cache_find(const char *host){
    int64_t now = mono_s();
    for(int i = 0; i < CACHE_N; i++){
        if(!s_cache[i].used || strcmp(s_cache[i].host, host) != 0) continue;
        if(s_cache[i].expires <= now){
            s_cache[i].used = 0;
            return NULL;
        }
        return &s_cache[i];
    }
    return NULL;
}

static void cache_remove(const char *host){
    for(int i = 0; i < CACHE_N; i++){
        if(s_cache[i].used && strcmp(s_cache[i].host, host) == 0)
            s_cache[i].used = 0;
    }
}

static void cache_store(const char *host, const struct in_addr *ips, int n){
    if(!host || !host[0] || !ips || n <= 0) return;
    if(n > NETRESOLVE_MAX_CANDIDATES) n = NETRESOLVE_MAX_CANDIDATES;
    unsigned slot = s_cache_next++ % CACHE_N;
    int found = 0;
    for(int i = 0; i < CACHE_N; i++){
        if(s_cache[i].used && !strcmp(s_cache[i].host, host)){
            slot = (unsigned)i;
            found = 1;
            break;
        }
    }
    if(!found){
        for(int i = 0; i < CACHE_N; i++){
            if(!s_cache[i].used){ slot = (unsigned)i; break; }
        }
    }
    memset(&s_cache[slot], 0, sizeof s_cache[slot]);
    snprintf(s_cache[slot].host, sizeof s_cache[slot].host, "%s", host);
    memcpy(s_cache[slot].ip, ips, (size_t)n * sizeof *ips);
    s_cache[slot].n = n;
    s_cache[slot].expires = mono_s() + CACHE_TTL_S;
    s_cache[slot].used = 1;
}

static unsigned rot_for(const char *host, int bump){
    unsigned slot = CACHE_N;
    for(unsigned i = 0; i < CACHE_N; i++){
        if(s_rot[i].used && !strcmp(s_rot[i].host, host)){
            slot = i; break;
        }
    }
    if(slot == CACHE_N){
        for(unsigned i = 0; i < CACHE_N; i++)
            if(!s_rot[i].used){ slot = i; break; }
        if(slot == CACHE_N) slot = 0;
        memset(&s_rot[slot], 0, sizeof s_rot[slot]);
        snprintf(s_rot[slot].host, sizeof s_rot[slot].host, "%s", host);
        s_rot[slot].used = 1;
    }
    if(bump) s_rot[slot].rot++;
    return s_rot[slot].rot;
}

static const char *const *fallback_for(const char *host){
    /* As last resort when every DNS path fails. SNI/Host still carry the real
     * hostname, so any valid edge IP for that service is acceptable. */
    static const char *const gw[] = {
        "162.159.133.234", "162.159.134.234", "162.159.135.234",
        "162.159.130.234", "162.159.136.234", "162.159.137.234",
        "162.159.138.234", "162.159.128.234", "162.159.129.234", NULL
    };
    static const char *const discord[] = {
        "162.159.135.232", "162.159.128.233", "162.159.138.232",
        "162.159.137.232", "162.159.136.232", "162.159.134.232",
        "162.159.133.232", "162.159.130.232", NULL
    };
    static const char *const rawgh[] = {
        "185.199.108.133", "185.199.109.133",
        "185.199.110.133", "185.199.111.133", NULL
    };
    static const char *const pkgzone[] = { "144.76.82.43", NULL };
    static const char *const ghapi[] = {
        "140.82.112.6", "140.82.114.6", "140.82.116.6", NULL
    };
    if(!strcmp(host, "gateway.discord.gg")) return gw;
    if(!strcmp(host, "discord.com")) return discord;
    if(!strcmp(host, "raw.githubusercontent.com")) return rawgh;
    if(!strcmp(host, "pkg-zone.com")) return pkgzone;
    if(!strcmp(host, "api.github.com") || !strcmp(host, "github.com"))
        return ghapi;
    return NULL;
}

/* --- DNS wire format -------------------------------------------------- */

static int dns_build_query(const char *host, uint16_t id,
                           unsigned char *q, size_t cap, size_t *out_len){
    if(strlen(host) > 253 || cap < 17) return -1;
    q[0] = (unsigned char)(id >> 8);
    q[1] = (unsigned char)(id & 0xff);
    q[2] = 0x01; q[3] = 0x00;          /* RD */
    q[4] = 0x00; q[5] = 0x01;          /* QDCOUNT = 1 */
    memset(q + 6, 0, 6);
    size_t qn = 12;
    const char *p = host;
    while(*p){
        const char *dot = strchr(p, '.');
        size_t l = dot ? (size_t)(dot - p) : strlen(p);
        if(l == 0 || l > 63 || qn + 1 + l + 5 > cap) return -1;
        q[qn++] = (unsigned char)l;
        memcpy(q + qn, p, l);
        qn += l;
        if(!dot) break;
        p = dot + 1;
    }
    q[qn++] = 0;                       /* root label */
    q[qn++] = 0; q[qn++] = 1;          /* QTYPE = A */
    q[qn++] = 0; q[qn++] = 1;          /* QCLASS = IN */
    *out_len = qn;
    return 0;
}

/* Skip a DNS name (labels or compression pointer) at *off. */
static int dns_skip_name(const unsigned char *buf, size_t len, size_t *off){
    size_t p = *off;
    int hops = 0;
    while(p < len){
        unsigned char l = buf[p];
        if(l == 0){ p++; *off = p; return 0; }
        if((l & 0xc0) == 0xc0){
            if(p + 1 >= len) return -1;
            *off = p + 2;
            return 0;
        }
        if(l & 0xc0) return -1;
        if(hops++ > 128) return -1;
        if(p + 1 + (size_t)l > len) return -1;
        p += 1 + (size_t)l;
    }
    return -1;
}

/* Parse a DNS reply for A records and append public addresses to out.
 * Returns count of new A records, -2 on a truncated reply, -1 invalid. */
static int dns_parse_a(const unsigned char *buf, size_t len, uint16_t id,
                       struct in_addr *out, int *count, int max){
    if(!buf || len < 12) return -1;
    if((((uint16_t)buf[0] << 8) | buf[1]) != id) return -1;
    uint16_t flags = ((uint16_t)buf[2] << 8) | buf[3];
    if(!(flags & 0x8000)) return -1;        /* not a response */
    if((flags & 0x000f) != 0) return -1;    /* NXDOMAIN/SERVFAIL/etc */
    if(flags & 0x0200) return -2;           /* TC: need TCP retry */
    int qd = ((int)buf[4] << 8) | buf[5];
    int an = ((int)buf[6] << 8) | buf[7];
    size_t p = 12;
    for(int i = 0; i < qd; i++){
        if(dns_skip_name(buf, len, &p) != 0) return -1;
        if(p + 4 > len) return -1;
        p += 4;
    }
    int found = 0, seen = 0;
    for(int i = 0; i < an; i++){
        if(p >= len) return -1;
        if(dns_skip_name(buf, len, &p) != 0) return -1;
        if(p + 10 > len) return -1;
        uint16_t type = ((uint16_t)buf[p] << 8) | buf[p + 1];
        uint16_t cls  = ((uint16_t)buf[p + 2] << 8) | buf[p + 3];
        uint16_t rdlen = ((uint16_t)buf[p + 8] << 8) | buf[p + 9];
        p += 10;
        if(p + rdlen > len) return -1;
        if(type == 1 && cls == 1 && rdlen == 4){
            struct in_addr ip;
            memcpy(&ip, buf + p, 4);
            if(netresolve_is_public(&ip) && add_ip(out, count, max, &ip))
                found++;
        }
        p += rdlen;
        seen++;
    }
    if(seen < an) return -1;
    return found;
}

#ifdef ORBISRPC_SDK_PAYLOAD
/* Non-blocking connect with an explicit select() deadline. Returns a connected
 * fd or -1. keep_nonblock leaves O_NONBLOCK set on success. */
static int connect_ip_timeout(const struct in_addr *ip, int port,
                              int timeout_s, int keep_nonblock){
    if(!ip || port <= 0 || port > 65535) return -1;
    if(timeout_s <= 0) timeout_s = 5;
    if(timeout_s > CONNECT_TIMEOUT_MAX_S) timeout_s = CONNECT_TIMEOUT_MAX_S;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr = *ip;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if(fd < 0) return -1;
#ifdef SO_NOSIGPIPE
    { int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
    int fl = fcntl(fd, F_GETFL, 0);
    if(fl < 0){ close(fd); return -1; }
    if(fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0){ close(fd); return -1; }
    int r = connect(fd, (struct sockaddr *)&sa, sizeof sa);
    if(r != 0){
        if(errno != EINPROGRESS && errno != EWOULDBLOCK &&
           errno != EAGAIN && errno != EINTR){
            close(fd);
            return -1;
        }
        int64_t deadline = mono_ms() + (int64_t)timeout_s * 1000;
        for(;;){
            int64_t rem = deadline - mono_ms();
            if(rem <= 0){ close(fd); return -1; }
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            int pr = poll(&pfd, 1, (int)(rem > 1000 ? 1000 : rem));
            if(pr < 0){
                if(errno == EINTR) continue;
                close(fd);
                return -1;
            }
            if(pr == 0) continue;
            if(pfd.revents & (POLLERR | POLLHUP | POLLNVAL)){
                int soerr = 0; socklen_t sl = sizeof soerr;
                if(getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0 || soerr != 0){
                    close(fd);
                    return -1;
                }
            }
            break;
        }
        int soerr = 0;
        socklen_t sl = sizeof soerr;
        if(getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0 ||
           soerr != 0){
            close(fd);
            return -1;
        }
    }
    if(!keep_nonblock){
        if(fcntl(fd, F_SETFL, fl) < 0){ close(fd); return -1; }
    }
    return fd;
}

static int connect_raw(const char *ip, int port, int timeout_s, int nonblock){
    if(!ip) return -1;
    struct in_addr a;
    if(inet_pton(AF_INET, ip, &a) != 1) return -1;
    return connect_ip_timeout(&a, port, timeout_s, nonblock);
}

#endif

/* Start non-blocking TCP connects to every candidate at once and collect the
 * ones that succeed within timeout_s. A dead or black-holed edge therefore
 * costs one shared timeout, not timeout_s per IP. Returned fds stay
 * non-blocking. out_idx[i] is the candidate index for out_fds[i]. */
static int race_tcp_connect(const struct in_addr *ips, int n, int port,
                            int timeout_s, int *out_fds, int *out_idx,
                            int max_out){
    if(!ips || n <= 0 || !out_fds || !out_idx || max_out <= 0) return 0;
    if(timeout_s <= 0) timeout_s = 5;
    if(timeout_s > CONNECT_TIMEOUT_MAX_S) timeout_s = CONNECT_TIMEOUT_MAX_S;
    if(n > CONNECT_RACE_MAX) n = CONNECT_RACE_MAX;
    int fds[CONNECT_RACE_MAX];
    int idxs[CONNECT_RACE_MAX];
    int pending[CONNECT_RACE_MAX];
    int np = 0;
    for(int i = 0; i < n; i++){
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons((unsigned short)port);
        sa.sin_addr = ips[i];
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if(fd < 0) continue;
#ifdef SO_NOSIGPIPE
        { int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); }
#endif
        int fl = fcntl(fd, F_GETFL, 0);
        if(fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0){
            close(fd);
            continue;
        }
        int r = connect(fd, (struct sockaddr *)&sa, sizeof sa);
        if(r == 0){
            int k = 0;
            while(k < max_out && out_fds[k] >= 0) k++;
            if(k < max_out){ out_fds[k] = fd; out_idx[k] = i; }
            else close(fd);
            continue;
        }
        if(errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EAGAIN &&
           errno != EINTR){
            close(fd);
            continue;
        }
        fds[np] = fd;
        idxs[np] = i;
        pending[np] = 1;
        np++;
    }
    int64_t deadline = mono_ms() + (int64_t)timeout_s * 1000;
    while(np > 0){
        int64_t now = mono_ms();
        if(now >= deadline) break;
        int64_t remain = deadline - now;
        if(remain > 100) remain = 100;
        struct pollfd pfds[CONNECT_RACE_MAX];
        int map[CONNECT_RACE_MAX];
        int npoll = 0;
        for(int i = 0; i < np; i++){
            if(!pending[i]) continue;
            pfds[npoll].fd = fds[i];
            pfds[npoll].events = POLLOUT;
            pfds[npoll].revents = 0;
            map[npoll] = i;
            npoll++;
        }
        if(npoll == 0) break;
        int s = poll(pfds, (nfds_t)npoll, (int)remain);
        if(s < 0){
            if(errno == EINTR) continue;
            break;
        }
        if(s == 0) continue;
        int won = 0;
        for(int q = 0; q < npoll; q++){
            if(!(pfds[q].revents & (POLLOUT | POLLERR | POLLHUP | POLLNVAL))) continue;
            int i = map[q];
            if(!pending[i]) continue;
            pending[i] = 0;
            int soerr = 0;
            socklen_t sl = sizeof soerr;
            if(getsockopt(fds[i], SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 &&
               soerr == 0){
                int k = 0;
                while(k < max_out && out_fds[k] >= 0) k++;
                if(k < max_out){
                    out_fds[k] = fds[i]; out_idx[k] = idxs[i]; won = 1;
                } else close(fds[i]);
            } else {
                close(fds[i]);
            }
        }
        /* One healthy edge is enough: do not stall on dead/slow backups. */
        if(won) break;
    }
    for(int i = 0; i < np; i++)
        if(pending[i]) close(fds[i]);
    int cnt = 0;
    while(cnt < max_out && out_fds[cnt] >= 0) cnt++;
    return cnt;
}

/* Parallel UDP A query to all public resolvers, bounded by one 2s deadline.
 * Returns >0 new records added, or -1 when no resolver answered usefully. */
static int dns_query_udp_all(const char *host, struct in_addr *out,
                             int *count, int max){
    unsigned char q[512];
    size_t qn = 0;
    uint16_t id = (uint16_t)(0x7000u + (++s_query_seq & 0x0fffu));
    if(dns_build_query(host, id, q, sizeof q, &qn) != 0) return -1;

    int fds[sizeof PUBLIC_RESOLVERS / sizeof PUBLIC_RESOLVERS[0]];
    int active[sizeof PUBLIC_RESOLVERS / sizeof PUBLIC_RESOLVERS[0]];
    int nfd = 0;
    for(size_t i = 0; i < sizeof PUBLIC_RESOLVERS / sizeof PUBLIC_RESOLVERS[0]; i++){
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons(53);
        if(inet_pton(AF_INET, PUBLIC_RESOLVERS[i], &sa.sin_addr) != 1) continue;
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if(fd < 0) continue;
        int fl = fcntl(fd, F_GETFL, 0);
        if(fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0 ||
           connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0 ||
           send(fd, q, qn, 0) != (ssize_t)qn){
            close(fd);
            continue;
        }
        fds[nfd] = fd;
        active[nfd] = 1;
        nfd++;
    }
    if(nfd == 0) return -1;

    int rc = -1;
    int64_t now = mono_ms();
    int64_t deadline = now + UDP_TOTAL_TIMEOUT_S * 1000;
    int64_t quiet_at = 0;
    while(now < deadline){
        int64_t limit = deadline;
        if(quiet_at > 0 && quiet_at < limit) limit = quiet_at;
        if(now >= limit) break;
        int remain = (int)(limit - now);
        int64_t poll_ms = remain > 100 ? 100 : remain;
        struct pollfd pfds[sizeof PUBLIC_RESOLVERS / sizeof PUBLIC_RESOLVERS[0]];
        int map[sizeof PUBLIC_RESOLVERS / sizeof PUBLIC_RESOLVERS[0]];
        int np = 0;
        for(int i = 0; i < nfd; i++){
            if(!active[i]) continue;
            pfds[np].fd = fds[i];
            pfds[np].events = POLLIN;
            pfds[np].revents = 0;
            map[np] = i;
            np++;
        }
        if(np == 0) break;
        int s = poll(pfds, (nfds_t)np, (int)poll_ms);
        now = mono_ms();
        if(s < 0){
            if(errno == EINTR) continue;
            break;
        }
        if(s == 0) continue;
        for(int q = 0; q < np; q++){
            if(!(pfds[q].revents & (POLLIN | POLLERR | POLLHUP))) continue;
            int i = map[q];
            if(!active[i]) continue;
            active[i] = 0;
            unsigned char rep[512];
            ssize_t n = recv(fds[i], (char *)rep, sizeof rep, 0);
            if(n >= 12){
                int before = *count;
                int got = dns_parse_a(rep, (size_t)n, id, out, count, max);
                if(got >= 0 && *count > before){
                    rc = *count - before;
                    if(quiet_at == 0) quiet_at = now + UDP_GATHER_MS;
                }
            }
        }
    }
    for(int i = 0; i < nfd; i++) close(fds[i]);
    return rc;
}

static int dns_tcp_exchange(int fd, const unsigned char *q, size_t qn,
                            uint16_t id, struct in_addr *out, int *count,
                            int max, int64_t dl){
    struct timeval tv = { .tv_sec = 1, .tv_usec = 500000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    unsigned char msg[514];
    msg[0] = (unsigned char)(qn >> 8);
    msg[1] = (unsigned char)(qn & 0xff);
    memcpy(msg + 2, q, qn);
    int rc = -1;
    size_t sent = 0, total = qn + 2;
    while(sent < total && mono_ms() < dl){
        ssize_t w = send(fd, msg + sent, total - sent, 0);
        if(w > 0){ sent += (size_t)w; continue; }
        if(errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR){
            usleep(5000);
            continue;
        }
        break;
    }
    if(sent == total && mono_ms() < dl){
        unsigned char hdr[2];
        size_t got = 0;
        while(got < 2 && mono_ms() < dl){
            ssize_t r = recv(fd, (char *)hdr + got, 2 - got, 0);
            if(r > 0){ got += (size_t)r; continue; }
            if(r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)){
                usleep(5000);
                continue;
            }
            break;
        }
        if(got == 2){
            size_t rlen = ((size_t)hdr[0] << 8) | hdr[1];
            if(rlen > 0 && rlen <= 4096){
                unsigned char *rep = (unsigned char *)malloc(rlen);
                if(rep){
                    size_t have = 0;
                    while(have < rlen && mono_ms() < dl){
                        ssize_t r = recv(fd, (char *)rep + have, rlen - have, 0);
                        if(r > 0){ have += (size_t)r; continue; }
                        if(r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                                     errno == EINTR)){
                            usleep(5000);
                            continue;
                        }
                        break;
                    }
                    if(have == rlen){
                        int before = *count;
                        int got_a = dns_parse_a(rep, rlen, id, out, count, max);
                        if(got_a >= 0 && *count > before)
                            rc = *count - before;
                    }
                    free(rep);
                }
            }
        }
    }
    return rc;
}

static int dns_query_tcp_all(const char *host, struct in_addr *out,
                             int *count, int max){
    unsigned char q[512];
    size_t qn = 0;
    uint16_t id = (uint16_t)(0x7000u + (++s_query_seq & 0x0fffu));
    if(dns_build_query(host, id, q, sizeof q, &qn) != 0) return -1;
    struct in_addr resolvers[sizeof PUBLIC_RESOLVERS / sizeof PUBLIC_RESOLVERS[0]];
    int nr = 0;
    for(size_t i = 0; i < sizeof PUBLIC_RESOLVERS / sizeof PUBLIC_RESOLVERS[0]; i++){
        struct in_addr a;
        if(inet_pton(AF_INET, PUBLIC_RESOLVERS[i], &a) == 1)
            resolvers[nr++] = a;
    }
    if(nr == 0) return -1;
    int fds[CONNECT_RACE_MAX], idx[CONNECT_RACE_MAX];
    for(int i = 0; i < CONNECT_RACE_MAX; i++){ fds[i] = -1; idx[i] = -1; }
    int nready = race_tcp_connect(resolvers, nr, 53, TCP_QUERY_TIMEOUT_S,
                                  fds, idx, CONNECT_RACE_MAX);
    int rc = -1;
    int64_t dl = mono_ms() + 2500;
    for(int i = 0; i < nready; i++){
        if(mono_ms() >= dl){ close(fds[i]); fds[i] = -1; continue; }
        int before = *count;
        int got = dns_tcp_exchange(fds[i], q, qn, id, out, count, max, dl);
        close(fds[i]);
        fds[i] = -1;                       /* prevent double close below */
        if(got > 0){
            rc = *count - before;
            break;
        }
    }
    for(int i = 0; i < nready; i++)
        if(fds[i] >= 0) close(fds[i]);
    return rc;
}

#if defined(ORBISRPC_SDK_PAYLOAD) || defined(ORBISRPC_NETRESOLVE_TEST)
/* Decode an HTTP response from DoH into the DNS message, then parse A RRs. */
static int doh_parse_reply(const unsigned char *raw, size_t rawlen, uint16_t id,
                           struct in_addr *out, int *count, int max){
    const unsigned char *hdr_end = NULL;
    for(size_t i = 0; i + 4 <= rawlen; i++){
        if(!memcmp(raw + i, "\r\n\r\n", 4)){ hdr_end = raw + i + 4; break; }
    }
    if(!hdr_end) return -1;
    if(rawlen < 12 || memcmp(raw, "HTTP/1.", 7) != 0) return -1;
    if(raw[9] != '2') return -1;
    size_t hlen = (size_t)(hdr_end - raw);
    long content_len = -1;
    int chunked = 0;
    {
        const unsigned char *line = raw;
        while(line < hdr_end){
            const unsigned char *nl = line;
            while(nl + 1 < hdr_end && !(nl[0] == '\r' && nl[1] == '\n')) nl++;
            if(nl + 1 >= hdr_end || nl == line) break;
            const unsigned char *colon = memchr(line, ':', (size_t)(nl - line));
            if(colon){
                size_t nlen = (size_t)(colon - line);
                const unsigned char *val = colon + 1;
                while(val < nl && (*val == ' ' || *val == '\t')) val++;
                size_t vlen = (size_t)(nl - val);
                if(nlen == 14 && !strncasecmp((const char *)line, "content-length", 14)){
                    /* Bounded decimal parse; reject overflow, junk, or a body
                     * larger than anything a DNS reply could legitimately be. */
                    if(vlen == 0 || vlen > 9) return -1;
                    unsigned long cl = 0;
                    for(size_t k = 0; k < vlen; k++){
                        if(val[k] < '0' || val[k] > '9') return -1;
                        cl = cl * 10 + (unsigned long)(val[k] - '0');
                    }
                    if(cl > DOH_BODY_MAX) return -1;
                    content_len = (long)cl;
                } else if(nlen == 17 &&
                          !strncasecmp((const char *)line, "transfer-encoding", 17) &&
                          vlen >= 7 &&
                          !strncasecmp((const char *)(val + vlen - 7), "chunked", 7)){
                    chunked = 1;
                }
            }
            line = nl + 2;
        }
    }
    const unsigned char *body = raw + hlen;
    size_t blen = rawlen - hlen;
    if(chunked){
        unsigned char *tmp = (unsigned char *)malloc(DOH_BODY_MAX);
        if(!tmp) return -1;
        size_t bl = 0, pos = 0;
        int done = 0;
        int rc = -1;
        while(pos < blen){
            /* chunk-size [;ext] CRLF */
            size_t le = pos;
            while(le + 1 < blen && !(body[le] == '\r' && body[le + 1] == '\n')) le++;
            if(le + 1 >= blen) break;
            size_t semi = pos;
            while(semi < le && body[semi] != ';') semi++;
            if(semi == pos || semi - pos > 8) break;
            unsigned long cn = 0;
            int bad = 0;
            for(size_t k = pos; k < semi; k++){
                unsigned char c = body[k];
                unsigned d;
                if(c >= '0' && c <= '9') d = (unsigned)(c - '0');
                else if(c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
                else if(c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
                else { bad = 1; break; }
                cn = (cn << 4) | d;
                if(cn > DOH_BODY_MAX){ bad = 1; break; }
            }
            if(bad) break;
            pos = le + 2;
            if(cn == 0){
                /* Trailer section: zero or more header lines then blank CRLF. */
                for(;;){
                    if(pos + 2 > blen) break;
                    if(body[pos] == '\r' && body[pos + 1] == '\n'){
                        done = 1;
                        break;
                    }
                    size_t te = pos;
                    while(te + 1 < blen && !(body[te] == '\r' && body[te + 1] == '\n')) te++;
                    if(te + 1 >= blen) break;
                    pos = te + 2;
                }
                break;
            }
            if(pos + cn + 2 > blen || bl + cn > DOH_BODY_MAX) break;
            memcpy(tmp + bl, body + pos, (size_t)cn);
            bl += (size_t)cn;
            pos += (size_t)cn;
            if(body[pos] != '\r' || body[pos + 1] != '\n') break;
            pos += 2;
        }
        if(done) rc = dns_parse_a(tmp, bl, id, out, count, max);
        free(tmp);
        return rc;
    }
    if(content_len >= 0){
        if((size_t)content_len > blen) return -1;
        if((size_t)content_len < blen) blen = (size_t)content_len;
    }
    if(blen < 12 || blen > DOH_BODY_MAX) return -1;
    return dns_parse_a(body, blen, id, out, count, max);
}
#endif

#ifdef ORBISRPC_SDK_PAYLOAD
static int dns_query_doh(const char *host, const char *ip,
                         const char *server_name,
                         struct in_addr *out, int *count, int max,
                         int64_t overall_dl){
    unsigned char q[512];
    size_t qn = 0;
    uint16_t id = (uint16_t)(0x7000u + (++s_query_seq & 0x0fffu));
    if(dns_build_query(host, id, q, sizeof q, &qn) != 0) return -1;
    /* One absolute deadline covers connect + handshake + both writes + read.
     * Previously each phase had its own timeout, so a black-holed DoH edge
     * could stall the gateway loop for tens of seconds. */
    int64_t now = mono_ms();
    int64_t dl = now + 3000;
    if(dl > overall_dl) dl = overall_dl;
    int64_t rem = dl - now;
    if(rem < 150) return -1;
    int ct = (int)((rem + 999) / 1000);
    if(ct > 3) ct = 3;
    if(ct < 1) ct = 1;
    int fd = connect_raw(ip, 443, ct, 1);
    if(fd < 0) return -1;
    {
        struct timeval tv = { .tv_sec = ct, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    }
    int ht = (int)((dl - mono_ms() + 999) / 1000);
    if(ht > 4) ht = 4;
    if(ht < 1) ht = 1;
    tls_ctx_t *t = tls_start_timeout(fd, server_name, ht);
    if(!t){ close(fd); return -1; }
    char req[320];
    int rl = snprintf(req, sizeof req,
        "POST /dns-query HTTP/1.1\r\nHost: %s\r\n"
        "Accept: application/dns-message\r\n"
        "Content-Type: application/dns-message\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n",
        server_name, qn);
    int64_t wrem = dl - mono_ms();
    if(wrem < 100) wrem = 100;
    int64_t wdl_s = mono_s() + (wrem + 999) / 1000;
    int rc = -1;
    if(rl > 0 && rl < (int)sizeof req &&
       tls_write_deadline(t, req, (size_t)rl, wdl_s) == rl &&
       tls_write_deadline(t, q, qn, wdl_s) == (int)qn){
        unsigned char *raw = (unsigned char *)malloc(DOH_BODY_MAX + 2048);
        if(!raw){ tls_free(t); return -1; }
        size_t rcap = DOH_BODY_MAX + 2048;
        size_t rlen = 0;
        int idle = 0;
        while(rlen < rcap - 1 && mono_ms() < dl && idle < 800){
            int r = tls_read(t, raw + rlen, rcap - 1 - rlen);
            if(r < 0) break;
            if(r == 0){ idle++; usleep(10000); continue; }
            idle = 0;
            rlen += (size_t)r;
            /* Stop as soon as headers + Content-Length are complete. */
            const unsigned char *he = NULL;
            for(size_t i = 0; i + 4 <= rlen; i++)
                if(!memcmp(raw + i, "\r\n\r\n", 4)){ he = raw + i + 4; break; }
            if(he){
                const unsigned char *cl = NULL;
                size_t hlen = (size_t)(he - raw);
                for(size_t i = 0; i + 15 <= hlen; i++){
                    if(i > 0 && raw[i - 1] != '\n') continue;
                    if(!strncasecmp((const char *)(raw + i), "content-length:", 15)){
                        cl = raw + i + 15; break;
                    }
                }
                if(cl){
                    while(cl < he && (*cl == ' ' || *cl == '\t')) cl++;
                    unsigned long clv = 0;
                    int nd = 0;
                    while(cl < he && *cl >= '0' && *cl <= '9' && nd < 9){
                        clv = clv * 10 + (unsigned long)(*cl - '0'); cl++; nd++;
                    }
                    if(clv <= DOH_BODY_MAX && hlen + clv <= rcap && rlen >= hlen + clv) break;
                }
            }
        }
        if(rlen > 0 && doh_parse_reply(raw, rlen, id, out, count, max) > 0)
            rc = 1;
        free(raw);
    }
    tls_free(t);
    return rc;
}

static int dns_query_doh_all(const char *host, struct in_addr *out,
                             int *count, int max){
    static const struct { const char *ip; const char *name; } doh[] = {
        { "8.8.8.8", "dns.google" },
        { "9.9.9.9", "dns.quad9.net" }
    };
    int64_t overall_dl = mono_ms() + 6000;
    for(size_t i = 0; i < sizeof doh / sizeof doh[0]; i++){
        if(mono_ms() >= overall_dl) break;
        int before = *count;
        int got = dns_query_doh(host, doh[i].ip, doh[i].name,
                                out, count, max, overall_dl);
        if(got > 0){
            log_msg("resolve: %s -> %d address(es) via doh %s",
                    host, *count - before, doh[i].name);
            return *count - before;
        }
    }
    return -1;
}
#endif

/* Resolve host and fill out. refresh=1 bypasses the cache and asks every
 * source, merging addresses, so a failed cached answer can be replaced. */
static int resolve_host(const char *host, struct in_addr *out, int max,
                        int refresh){
    if(!host || !out || max <= 0) return 0;
    /* Always gather/cache the full candidate set even when a caller only asks
     * for a few, so a later caller with a larger max gets every address. */
    int want = max > NETRESOLVE_MAX_CANDIDATES ? NETRESOLVE_MAX_CANDIDATES : max;
    max = NETRESOLVE_MAX_CANDIDATES;
    char norm[CACHE_HOST_MAX];
    if(normalize_host(host, norm, sizeof norm) != 0) return 0;

    struct in_addr lit;
    if(inet_pton(AF_INET, norm, &lit) == 1){
        out[0] = lit;
        return 1;
    }

    if(!refresh){
        struct cache_entry *ce = cache_find(norm);
        if(ce){
            int n = ce->n;
            if(n > want) n = want;
            memcpy(out, ce->ip, (size_t)n * sizeof *out);
            return n;
        }
    }

    struct in_addr cand[NETRESOLVE_MAX_CANDIDATES];
    int nc = 0;

#ifndef ORBISRPC_SDK_PAYLOAD
    /* Host builds exercise the libc resolver too. On the console we skip it:
     * Sony's resolver can block for tens of seconds on a dead DNS server, and
     * every observed failure was a failure or hijack anyway. Public DNS UDP,
     * TCP/53, DoH and fallbacks are all bounded and deterministic. */
    {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if(getaddrinfo(norm, "0", &hints, &res) == 0 && res){
            for(struct addrinfo *ai = res; ai; ai = ai->ai_next){
                if(ai->ai_family != AF_INET || !ai->ai_addr ||
                   ai->ai_addrlen < sizeof(struct sockaddr_in)) continue;
                struct in_addr ip = ((struct sockaddr_in *)ai->ai_addr)->sin_addr;
                if(!netresolve_is_public(&ip)){
                    const unsigned char *q = (const unsigned char *)&ip.s_addr;
                    log_msg("resolve: ignoring non-public answer for %s: %u.%u.%u.%u",
                            norm, q[0], q[1], q[2], q[3]);
                    continue;
                }
                add_ip(cand, &nc, max, &ip);
            }
            freeaddrinfo(res);
            if(nc > 0)
                log_msg("resolve: %s -> %d address(es) via system dns", norm, nc);
        } else {
            log_msg("resolve fail (system): %s", norm);
        }
    }
#endif

    int udp_ok = 0, tcp_ok = 0;
    if(nc == 0 || refresh){
        int before = nc;
        if(dns_query_udp_all(norm, cand, &nc, max) > 0){
            udp_ok = 1;
            log_msg("resolve: %s -> +%d address(es) via public udp dns",
                    norm, nc - before);
        }
    }

    if(nc == 0 || (refresh && !udp_ok)){
        int before = nc;
        if(dns_query_tcp_all(norm, cand, &nc, max) > 0){
            tcp_ok = 1;
            log_msg("resolve: %s -> +%d address(es) via public tcp dns",
                    norm, nc - before);
        }
    }

#ifdef ORBISRPC_SDK_PAYLOAD
    if(nc == 0 || (refresh && !udp_ok && !tcp_ok)){
        dns_query_doh_all(norm, cand, &nc, max);
    }
#else
    (void)tcp_ok;
#endif

    {
        const char *const *fb = fallback_for(norm);
        if(fb){
            int before = nc;
            for(size_t i = 0; fb[i]; i++){
                struct in_addr ip;
                if(inet_pton(AF_INET, fb[i], &ip) == 1)
                    add_ip(cand, &nc, max, &ip);
            }
            if(nc > before)
                log_msg("resolve: added %d direct fallback(s) for %s",
                        nc - before, norm);
        }
    }

    if(nc == 0){
        log_msg("resolve fail: %s", norm);
        cache_remove(norm);
        return 0;
    }

    {
        unsigned rot = rot_for(norm, 0);
        if(rot && nc > 1){
            unsigned k = rot % (unsigned)nc;
            if(k){
                struct in_addr tmp[NETRESOLVE_MAX_CANDIDATES];
                for(int i = 0; i < nc; i++)
                    tmp[i] = cand[(i + (int)k) % nc];
                memcpy(cand, tmp, (size_t)nc * sizeof *cand);
            }
        }
    }
    /* Stable partition: freshly healthy candidates first, recently failed
     * edge IPs last. If every candidate has failed before, keep the rotated
     * order so we still make progress. */
    if(nc > 1){
        struct in_addr tmp[NETRESOLVE_MAX_CANDIDATES];
        int tn = 0;
        for(int i = 0; i < nc; i++)
            if(!fail_is(norm, &cand[i])) tmp[tn++] = cand[i];
        for(int i = 0; i < nc; i++)
            if(fail_is(norm, &cand[i])) tmp[tn++] = cand[i];
        if(tn == nc) memcpy(cand, tmp, (size_t)nc * sizeof *cand);
    }
    cache_store(norm, cand, nc);
    {
        int cp = nc > want ? want : nc;
        memcpy(out, cand, (size_t)cp * sizeof *out);
        return cp;
    }
}

int netresolve_ipv4(const char *host, struct in_addr *out, int max){
    return resolve_host(host, out, max, 0);
}

void netresolve_invalidate(const char *host){
    char norm[CACHE_HOST_MAX];
    if(normalize_host(host, norm, sizeof norm) != 0) return;
    cache_remove(norm);
    (void)rot_for(norm, 1);
}

static int addr_tried(const struct in_addr *tried, int n,
                      const struct in_addr *ip){
    for(int i = 0; i < n; i++)
        if(tried[i].s_addr == ip->s_addr) return 1;
    return 0;
}

static void log_cand(const char *norm, const struct in_addr *ip, int port,
                     int idx, int total, const char *how){
    const unsigned char *q = (const unsigned char *)&ip->s_addr;
    log_msg("%s %s -> %u.%u.%u.%u:%d (candidate %d/%d)",
            how, norm, q[0], q[1], q[2], q[3], port, idx + 1, total);
}

int netresolve_connect(const char *host, int port, int connect_timeout_s){
    if(!host || !host[0] || port <= 0 || port > 65535) return -1;
    char norm[CACHE_HOST_MAX];
    if(normalize_host(host, norm, sizeof norm) != 0) return -1;
    if(connect_timeout_s <= 0) connect_timeout_s = 5;
    if(connect_timeout_s > CONNECT_TIMEOUT_MAX_S) connect_timeout_s = CONNECT_TIMEOUT_MAX_S;

    struct in_addr cand[NETRESOLVE_MAX_CANDIDATES];
    struct in_addr tried[NETRESOLVE_MAX_CANDIDATES * 2];
    int ntried = 0;
    /* Start the connect budget AFTER the first resolution completes: slow but
     * successful DNS must never eat the whole deadline and skip connecting. */
    int64_t overall_dl = 0;
    for(int round = 0; round < 2; round++){
        if(round == 1 && overall_dl && mono_ms() >= overall_dl) break;
        int nc = resolve_host(host, cand, NETRESOLVE_MAX_CANDIDATES, round == 1);
        if(overall_dl == 0) overall_dl = mono_ms() + ((int64_t)connect_timeout_s + 3) * 1000;
        if(nc <= 0){
            if(round == 0) continue;
            break;
        }
        if(round == 1)
            log_msg("resolve: refreshed %s -> %d candidate(s)", norm, nc);
        struct in_addr fresh[CONNECT_RACE_MAX];
        int nf = 0;
        for(int i = 0; i < nc && nf < CONNECT_RACE_MAX; i++){
            if(addr_tried(tried, ntried, &cand[i])) continue;
            if(ntried < (int)(sizeof tried / sizeof tried[0]))
                tried[ntried++] = cand[i];
            fresh[nf++] = cand[i];
            log_cand(norm, &cand[i], port, i, nc, "dial");
        }
        if(nf == 0){
            if(round == 0) cache_remove(norm);
            continue;
        }
        int fds[CONNECT_RACE_MAX], idx[CONNECT_RACE_MAX];
        for(int i = 0; i < CONNECT_RACE_MAX; i++){ fds[i] = -1; idx[i] = -1; }
        int nr = race_tcp_connect(fresh, nf, port, connect_timeout_s,
                                  fds, idx, CONNECT_RACE_MAX);
        for(int k = 0; k < nr; k++){
            int i = idx[k];
            if(i >= 0 && i < nf && fds[k] >= 0){
                int fl = fcntl(fds[k], F_GETFL, 0);
                if(fl >= 0) fcntl(fds[k], F_SETFL, fl & ~O_NONBLOCK);
                fail_clear(norm, &fresh[i]);
                for(int j = k + 1; j < nr; j++)
                    if(fds[j] >= 0) close(fds[j]);
                return fds[k];
            }
            if(fds[k] >= 0) close(fds[k]);
        }
        for(int i = 0; i < nf; i++){
            const unsigned char *q = (const unsigned char *)&fresh[i].s_addr;
            log_msg("connect fail (timeout/refused) to %s:%d via %u.%u.%u.%u",
                    norm, port, q[0], q[1], q[2], q[3]);
            fail_mark(norm, &fresh[i]);
        }
        if(round == 0) cache_remove(norm);
    }
    log_msg("connect fail: all candidates exhausted for %s:%d", norm, port);
    return -1;
}

#ifdef ORBISRPC_SDK_PAYLOAD
int netresolve_tls_connect(const char *host, int port, int connect_timeout_s,
                           int io_timeout_s, int nonblock,
                           tls_ctx_t **out_tls, int *out_fd){
    if(out_tls) *out_tls = NULL;
    if(out_fd) *out_fd = -1;
    if(!host || !host[0] || port <= 0 || port > 65535) return -1;
    char norm[CACHE_HOST_MAX];
    if(normalize_host(host, norm, sizeof norm) != 0) return -1;
    if(connect_timeout_s <= 0) connect_timeout_s = 5;
    if(connect_timeout_s > CONNECT_TIMEOUT_MAX_S) connect_timeout_s = CONNECT_TIMEOUT_MAX_S;
    if(io_timeout_s <= 0) io_timeout_s = 15;
    int hs_timeout = io_timeout_s > 6 ? 6 : io_timeout_s;
    if(hs_timeout < 2) hs_timeout = 2;

    struct in_addr cand[NETRESOLVE_MAX_CANDIDATES];
    struct in_addr tried[NETRESOLVE_MAX_CANDIDATES * 2];
    int ntried = 0;
    int64_t overall_dl = 0;
    for(int round = 0; round < 2; round++){
        if(round == 1 && overall_dl && mono_ms() >= overall_dl) break;
        int nc = resolve_host(host, cand, NETRESOLVE_MAX_CANDIDATES, round == 1);
        if(overall_dl == 0) overall_dl = mono_ms() + 30000;
        if(nc <= 0){
            if(round == 0) continue;
            break;
        }
        if(round == 1)
            log_msg("resolve: refreshed %s -> %d candidate(s)", norm, nc);
        struct in_addr fresh[CONNECT_RACE_MAX];
        int nf = 0;
        for(int i = 0; i < nc && nf < CONNECT_RACE_MAX; i++){
            if(addr_tried(tried, ntried, &cand[i])) continue;
            if(ntried < (int)(sizeof tried / sizeof tried[0]))
                tried[ntried++] = cand[i];
            fresh[nf++] = cand[i];
            log_cand(norm, &cand[i], port, i, nc, "dial");
        }
        if(nf == 0){
            if(round == 0) cache_remove(norm);
            continue;
        }
        int fds[CONNECT_RACE_MAX], idx[CONNECT_RACE_MAX];
        for(int i = 0; i < CONNECT_RACE_MAX; i++){ fds[i] = -1; idx[i] = -1; }
        int nr = race_tcp_connect(fresh, nf, port, connect_timeout_s,
                                  fds, idx, CONNECT_RACE_MAX);
        int was_ready[CONNECT_RACE_MAX] = {0};
        for(int k = 0; k < nr; k++)
            if(idx[k] >= 0 && idx[k] < nf) was_ready[idx[k]] = 1;
        for(int k = 0; k < nr; k++){
            int i = idx[k];
            int fd = fds[k];
            if(i < 0 || i >= nf || fd < 0) continue;
            if(mono_ms() >= overall_dl){
                close(fd);
                fds[k] = -1;
                continue;
            }
            const unsigned char *q = (const unsigned char *)&fresh[i].s_addr;
            {
                struct timeval tv = { .tv_sec = io_timeout_s, .tv_usec = 0 };
                setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            }
            int64_t rem = overall_dl - mono_ms();
            if(rem <= 0){
                for(int j = k; j < nr; j++)
                    if(fds[j] >= 0){ close(fds[j]); fds[j] = -1; }
                break;
            }
            int hs = hs_timeout;
            if(rem / 1000 < hs) hs = (int)(rem / 1000);
            if(hs < 1) hs = 1;
            tls_ctx_t *t = tls_start_timeout(fd, norm, hs);
            if(!t){
                log_msg("tls/connect failed via %u.%u.%u.%u; trying next candidate",
                        q[0], q[1], q[2], q[3]);
                close(fd);
                fds[k] = -1;
                fail_mark(norm, &fresh[i]);
                continue;
            }
            if(!nonblock){
                int fl = fcntl(fd, F_GETFL, 0);
                if(fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
            }
            fail_clear(norm, &fresh[i]);
            for(int j = 0; j < nr; j++)
                if(j != k && fds[j] >= 0) close(fds[j]);
            if(out_tls) *out_tls = t;
            if(out_fd) *out_fd = fd;
            return 0;
        }
        for(int i = 0; i < nf; i++)
            if(!was_ready[i]) fail_mark(norm, &fresh[i]);
        if(round == 0) cache_remove(norm);
    }
    log_msg("connect fail: all candidates exhausted for %s:%d (tls)",
            norm, port);
    return -1;
}
#endif

#ifdef ORBISRPC_NETRESOLVE_TEST
int netresolve_test_dns_parse(const unsigned char *buf, size_t len, uint16_t id,
                              struct in_addr *out, int *count, int max){
    return dns_parse_a(buf, len, id, out, count, max);
}
#if defined(ORBISRPC_SDK_PAYLOAD) || defined(ORBISRPC_NETRESOLVE_TEST)
int netresolve_test_doh_parse(const unsigned char *raw, size_t rawlen,
                              uint16_t id, struct in_addr *out, int *count,
                              int max){
    return doh_parse_reply(raw, rawlen, id, out, count, max);
}
#endif
int netresolve_test_normalize(const char *in, char *out, size_t cap){
    return normalize_host(in, out, cap);
}
int netresolve_test_build_query(const char *host, uint16_t id,
                                unsigned char *q, size_t cap, size_t *out_len){
    return dns_build_query(host, id, q, cap, out_len);
}
#endif
