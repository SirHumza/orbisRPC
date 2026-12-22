/* timesync.c - minimal SNTP client (RFC 5905, client mode only).
 * One UDP exchange per call; 3s I/O budget; any failure keeps the old
 * offset. Host-testable (POSIX only). */
#include "timesync.h"
#include "clock.h"
#include "log.h"
#include <string.h>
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

int time_sync(void){
    static const char *hosts[] = {
        "216.239.35.0", "162.159.200.1", "216.239.35.4"
    };
    /* One host per call, rotating: a full 3-host sweep can stall the
     * gateway loop (heartbeat starvation). Boot sweeps via time_sync_all();
     * hourly ticks call this (single <=~2s attempt, no DNS lookup). */
    static int next_host = 0;
    const char *h = hosts[next_host];
    next_host = (next_host + 1) % 3;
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
    for(int i = 0; i < 3; i++){
        if(time_sync() == 0) return 0;
    }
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
