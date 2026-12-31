/* timesync.c - minimal SNTP client (RFC 5905, client mode only).
 * One UDP exchange per call; 3s I/O budget; any failure keeps the old
 * offset. Host-testable (POSIX only). */
#include "timesync.h"
#include "clock.h"
#include "log.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <unistd.h>
#include <time.h>
#include <sys/time.h>
#include <stdint.h>
#ifdef ORBISRPC_SDK_PAYLOAD
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <stdlib.h>
#include <ctype.h>
#else
#include <orbis/Net.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#endif

#define NTP_EPOCH_OFFSET 2208988800u
#define NTP_PORT 123

static int64_t s_offset = 0;
static int s_synced = 0;

static int sntp_once(const char *host){
    unsigned char pkt[48];
    memset(pkt, 0, sizeof pkt);
    pkt[0] = 0x1b; /* LI=0, VN=3, Mode=3 (client) */
    /* Nonzero transmit timestamp (bytes 40..47): the server echoes it as the
     * originate timestamp (bytes 24..31), so stale/forged replies are rejected. */
    uint64_t nonce = (uint64_t)orbis_mono_s() ^ ((uint64_t)time(NULL) << 32) ^
                     0x9e3779b97f4a7c15ULL;
    if(!nonce) nonce = 0xa5a5a5a5a5a5a5a5ULL;
    for(int i = 0; i < 8; i++) pkt[40 + i] = (unsigned char)(nonce >> (56 - 8 * i));
#ifdef ORBISRPC_SDK_PAYLOAD
    /* Numeric IPv4 literals only: no getaddrinfo on the console, where a
     * dead/stalled DNS resolver would block the calling gateway loop
     * indefinitely. These addresses are stable anycast endpoints published
     * by Google (216.239.35.0/4) and Cloudflare (162.159.200.1). */
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(NTP_PORT);
    if(inet_pton(AF_INET, host, &addr.sin_addr) != 1) return -1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if(fd < 0) return -1;
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int ok = -1;
    /* Connect the UDP socket: recv() then only accepts the peer we
     * queried, instead of any spoofed datagram on the LAN. */
    if(connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0){
        close(fd);
        return -1;
    }
    if(send(fd, pkt, sizeof pkt, 0) == (int)sizeof pkt){
        unsigned char rep[48];
        ssize_t n = recv(fd, (char *)rep, sizeof rep, 0);
        if(n >= 48){
            /* Mode 4 = server; LI=3 = unsynchronized; stratum 0 = kiss-o'-death. */
            if((rep[0] & 0x7) != 4 || (rep[0] & 0xc0) == 0xc0 || rep[1] == 0){
                close(fd);
                return -1;
            }
            unsigned char expect[8];
            for(int i = 0; i < 8; i++) expect[i] = (unsigned char)(nonce >> (56 - 8 * i));
            if(memcmp(rep + 24, expect, 8) != 0){
                close(fd);
                return -1;
            }
            uint32_t tx;
            memcpy(&tx, rep + 40, 4);
            tx = ((tx & 0xff) << 24) | ((tx & 0xff00) << 8) |
                 ((tx & 0xff0000) >> 8) | ((tx & 0xff000000) >> 24);
            /* Sanity window Nov 2023..Dec 2034 (uint32 NTP wraps 2036):
             * a broken/malicious server cannot fling our clock. */
            if(tx > NTP_EPOCH_OFFSET + 1700000000u &&
               tx < NTP_EPOCH_OFFSET + 2050000000u){
                int64_t ntp_unix = (int64_t)(tx - NTP_EPOCH_OFFSET);
                s_offset = ntp_unix - (int64_t)time(NULL);
                s_synced = 1;
                ok = 0;
            }
        }
    }
    close(fd);
    return ok;
#else
    (void)host;
    return -1;
#endif
}

#ifdef ORBISRPC_SDK_PAYLOAD
/* ---- HTTP Date fallback -------------------------------------------------
 * Some networks block UDP/123 entirely, leaving the console's RTC wrong and
 * every TLS certificate check failing. Query a few plain-HTTP anycast
 * endpoints (port 80), parse the RFC 7231 Date header, and only accept a
 * time that two independent responses agree on. */
static int64_t days_from_civil(int y, unsigned m, unsigned d){
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? (unsigned)-3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

static int parse_http_date(const char *v, int64_t *out){
    if(!v || !out) return -1;
    char wd[4] = {0}, mon[4] = {0};
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
    if(sscanf(v, "%3[A-Za-z], %d %3[A-Za-z] %d %d:%d:%d GMT",
              wd, &day, mon, &year, &hh, &mm, &ss) != 7) return -1;
    static const char *const months[] = {
        "Jan","Feb","Mar","Apr","May","Jun",
        "Jul","Aug","Sep","Oct","Nov","Dec"
    };
    int m = 0;
    for(int i = 0; i < 12; i++)
        if(!strncmp(mon, months[i], 3)){ m = i + 1; break; }
    if(m == 0 || day < 1 || day > 31 || year < 2023 || year > 2034 ||
       hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60)
        return -1;
    int64_t days = days_from_civil(year, (unsigned)m, (unsigned)day);
    int64_t t = days * 86400 + (int64_t)hh * 3600 + (int64_t)mm * 60 + ss;
    if(t < 1700000000LL || t > 2050000000LL) return -1;
    *out = t;
    return 0;
}

/* Returns 0 and sets *out on a valid HTTP Date header. Bounded to 3s. */
static int http_date_once(const char *ip, const char *host, int64_t *out){
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(80);
    if(inet_pton(AF_INET, ip, &sa.sin_addr) != 1) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if(fd < 0) return -1;
    int fl = fcntl(fd, F_GETFL, 0);
    if(fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0){ close(fd); return -1; }
    int64_t deadline = orbis_mono_s() + 3;
    int r = connect(fd, (struct sockaddr *)&sa, sizeof sa);
    if(r != 0){
        if(errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EAGAIN &&
           errno != EINTR){ close(fd); return -1; }
        for(;;){
            int64_t rem = deadline - orbis_mono_s();
            if(rem <= 0){ close(fd); return -1; }
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            int pr = poll(&pfd, 1, (int)(rem * 1000));
            if(pr < 0){ if(errno == EINTR) continue; close(fd); return -1; }
            if(pr == 0) continue;
            break;
        }
        int soerr = 0; socklen_t sl = sizeof soerr;
        if(getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0 || soerr != 0){
            close(fd); return -1;
        }
    }
    char req[256];
    int rl = snprintf(req, sizeof req,
                      "GET / HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n",
                      host);
    if(rl <= 0 || rl >= (int)sizeof req){ close(fd); return -1; }
    size_t sent = 0;
    while(sent < (size_t)rl){
        int64_t rem = deadline - orbis_mono_s();
        if(rem <= 0){ close(fd); return -1; }
        struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
        int pr = poll(&pfd, 1, (int)(rem * 1000));
        if(pr < 0){ if(errno == EINTR) continue; close(fd); return -1; }
        if(pr == 0) continue;
        ssize_t w = send(fd, req + sent, (size_t)rl - sent, 0);
        if(w > 0){ sent += (size_t)w; continue; }
        if(w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        close(fd); return -1;
    }
    char buf[1024];
    size_t got = 0;
    int hdr_done = 0;
    while(got + 1 < sizeof buf && !hdr_done){
        int64_t rem = deadline - orbis_mono_s();
        if(rem <= 0) break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, (int)(rem * 1000));
        if(pr < 0){ if(errno == EINTR) continue; break; }
        if(pr == 0) break;
        ssize_t n = recv(fd, buf + got, sizeof buf - 1 - got, 0);
        if(n > 0){
            got += (size_t)n;
            buf[got] = 0;
            for(size_t i = 0; i + 4 <= got; i++){
                if(!memcmp(buf + i, "\r\n\r\n", 4)){ hdr_done = 1; break; }
            }
        } else if(n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)){
            continue;
        } else break;
    }
    close(fd);
    if(got < 12 || strncmp(buf, "HTTP/", 5) != 0) return -1;
    buf[got] = 0;
    const char *p = buf;
    while((p = strchr(p, '\n')) != NULL){
        p++;
        if(strncasecmp(p, "Date:", 5) == 0){
            const char *v = p + 5;
            while(*v == ' ' || *v == '\t') v++;
            return parse_http_date(v, out);
        }
    }
    return -1;
}
#endif

static int time_sync_http(void){
#ifdef ORBISRPC_SDK_PAYLOAD
    static const struct { const char *ip; const char *host; } hosts[] = {
        { "1.1.1.1", "one.one.one.one" },
        { "1.0.0.1", "one.one.one.one" },
        { "104.16.132.229", "discord.com" },
        { "162.159.128.233", "discord.com" },
        { "144.76.82.43", "pkg-zone.com" },
    };
    int64_t first = 0;
    const char *first_host = "";
    for(size_t i = 0; i < sizeof hosts / sizeof hosts[0]; i++){
        int64_t t = 0;
        if(http_date_once(hosts[i].ip, hosts[i].host, &t) != 0) continue;
        if(first == 0){ first = t; first_host = hosts[i].ip; continue; }
        int64_t diff = t >= first ? t - first : first - t;
        if(diff <= 120){
            int64_t now = (int64_t)time(NULL);
            s_offset = first - now;
            s_synced = 1;
            log_msg("time sync ok via http date %s/%s (offset %+llds)",
                    first_host, hosts[0].host, (long long)s_offset);
            return 0;
        }
        /* Disagreement: drop the earlier sample as the likely outlier. */
        first = t;
        first_host = hosts[i].ip;
    }
#endif
    return -1;
}

int time_sync(void){
    static const char *hosts[] = {
        "216.239.35.0", "162.159.200.1", "216.239.35.4",
        "216.239.35.8", "162.159.200.123", "216.239.35.12"
    };
    const int nhosts = (int)(sizeof hosts / sizeof hosts[0]);
    /* One host per call, rotating: a full sweep can stall the gateway loop
     * (heartbeat starvation). Boot sweeps via time_sync_all(); hourly ticks
     * call this (single <=~2s attempt, no DNS lookup). */
    static int next_host = 0;
    const char *h = hosts[next_host];
    next_host = (next_host + 1) % nhosts;
    if(sntp_once(h) == 0){
        log_msg("time sync ok via %s (offset %+llds)",
                h, (long long)s_offset);
        return 0;
    }
    log_msg("time sync via %s failed; using local clock (offset %+llds)",
            h, (long long)s_offset);
    return -1;
}

/* Boot sweep: try all hosts (bounded, once per boot, before first
 * connect — never in the live loop). */
int time_sync_all(void){
    for(int i = 0; i < 6; i++){
        if(time_sync() == 0) return 0;
    }
    /* UDP/123 blocked: fall back to HTTP Date (two-source agreement). */
    if(time_sync_http() == 0) return 0;
    log_msg("time sync failed via NTP and HTTP Date; using local clock");
    return -1;
}

int64_t time_fixed(void){
    return (int64_t)time(NULL) + s_offset;
}

int time_apply_offset(void){
    if(!s_synced) return -1;
    if(s_offset > -60 && s_offset < 60) return 0;
    int64_t target = (int64_t)time(NULL) + s_offset;
    if(compat_set_clock(target) != 0){
        log_msg("clock: settimeofday failed; keeping offset %+llds", (long long)s_offset);
        return -1;
    }
    log_msg("clock: stepped system time %+llds from NTP", (long long)s_offset);
    s_offset = 0;
    return 0;
}

#ifdef HEALTH_TESTABLE
void time_set_offset_for_test(int64_t off){
    s_offset = off;
    s_synced = 1;
}
#endif
