/* tmdb.c - Sony TMDB runtime resolver: HTTPS GET over TLS + cache.
 * One attempt, no retries: failure falls through to local appmeta/custom. */
#include "tmdb.h"
#include "clock.h"
#include "tmdb_crypto.h"
#include "log.h"
#include "tls.h"
#include "updater_http.h"
#ifdef ORBISRPC_SDK_PAYLOAD
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#else
#include <orbis/Net.h>
#include <orbis/Sysmodule.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#endif
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <sys/time.h>

#define TMDB_HOST "tmdb.np.dl.playstation.net"
#define TMDB_BODY_MAX 65536
#define TMDB_HTTPS_DEADLINE_S 12

#ifndef ORBISRPC_SDK_PAYLOAD
static int32_t s_pool = -1;
#endif
static int s_ready = 0;
/* Mirror ws.c net_ensure exactly: sysmodule first, static-once guard,
 * 128KB pool (4KB starves the resolver), and deliberately NO NetCtl
 * init inside game processes. */
static int net_up(void){
    if(s_ready) return 0;
#ifdef ORBISRPC_SDK_PAYLOAD
    /* BSD sockets need no init. */
    s_ready = 1;
    return 0;
#else
    uint32_t ur = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET);
    if((int)ur < 0){ log_msg("tmdb: load NET fail %d", (int)ur); return -1; }
    if(sceNetInit() < 0){ log_msg("tmdb: sceNetInit fail"); return -1; }
    s_pool = (int32_t)sceNetPoolCreate("tmdb", 128*1024, 0);
    if(s_pool < 0){ log_msg("tmdb: net pool fail %d", (int)s_pool); return -1; }
    s_ready = 1;
    return 0;
#endif
}

/* 8-entry cache: one lookup per title per process lifetime. */
#define TMDB_CACHE_N 8
static struct { char id[16]; char name[128]; char icon[256]; char category[8]; } s_cache[TMDB_CACHE_N];
static int s_cache_n = 0;


/* HTTPS GET over TLS (port 443) for the same TMDB paths. Uses the shared
 * chunked-aware HTTP parser. Returns body bytes or <=0. */
static int https_get_tmdb(const char *path, char *out, size_t cap, int *out_status){
    if(out_status) *out_status = 0;
    if(!path || !out || cap < 2) return -1;
    if(net_up() < 0) return -1;
#ifdef ORBISRPC_SDK_PAYLOAD
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if(getaddrinfo(TMDB_HOST, "443", &hints, &res) != 0 || !res){
        log_msg("tmdb: dns fail for %s", TMDB_HOST);
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if(fd < 0){ log_msg("tmdb: socket fail errno=%d", errno); freeaddrinfo(res); return -1; }
    struct timeval tv = { .tv_sec = TMDB_HTTPS_DEADLINE_S, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if(connect(fd, res->ai_addr, res->ai_addrlen) < 0){
        log_msg("tmdb: connect %s:443 fail errno=%d", TMDB_HOST, errno);
        freeaddrinfo(res); close(fd); return -1;
    }
    freeaddrinfo(res);
    {
        int fl = fcntl(fd, F_GETFL, 0);
        if(fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    tls_ctx_t *t = tls_start(fd, TMDB_HOST);
    if(!t){
        log_msg("tmdb: tls handshake failed for %s (see tls: lines above)", path);
        close(fd);
        return -1;
    }
    char req[512];
    int rl = snprintf(req, sizeof req,
        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Mozilla/5.0\r\nConnection: close\r\n\r\n",
        path, TMDB_HOST);
    if(rl <= 0 || rl >= (int)sizeof req){ tls_free(t); return -1; }
    if(tls_write(t, req, (size_t)rl) < 0){ tls_free(t); return -1; }
    static char raw[TMDB_BODY_MAX];
    size_t bl = 0;
    int64_t dl = orbis_mono_s() + TMDB_HTTPS_DEADLINE_S + 10;
    for(;;){
        char tmp[1024];
        int r = tls_read(t, tmp, sizeof tmp - 1);
        if(r < 0) break;
        if(r == 0){
            if(orbis_mono_s() > dl) break;
            usleep(20000);
            continue;
        }
        if(bl + (size_t)r >= sizeof raw) break;
        memcpy(raw + bl, tmp, (size_t)r);
        bl += (size_t)r;
        if(orbis_mono_s() > dl) break;
    }
    tls_free(t);
    if(bl == 0){ log_msg("tmdb: empty body for %s", path); return -1; }
    int st = 0;
    size_t olen = 0;
    char *body = upd_parse_response(raw, bl, cap, &st, &olen, NULL, 0);
    log_msg("tmdb: %s -> HTTP %d, %d body bytes", path, st, (int)olen);
    if(out_status) *out_status = st;
    if(!body || st != 200){ free(body); return -1; }
    if(olen >= cap){ free(body); return -1; }
    memcpy(out, body, olen);
    out[olen] = 0;
    free(body);
    return (int)olen;
#else
    return -1; /* host build has no TLS transport */
#endif
}

int tmdb_resolve(const char *titleId, char *name, size_t name_cap,
                 char *icon, size_t icon_cap){
    if(!titleId || !name || name_cap == 0) return -1;
    name[0] = 0; if(icon && icon_cap) icon[0] = 0;
    for(int i = 0; i < s_cache_n; i++){
        if(!strcmp(s_cache[i].id, titleId)){
            strncpy(name, s_cache[i].name, name_cap-1); name[name_cap-1] = 0;
            if(icon && icon_cap){ strncpy(icon, s_cache[i].icon, icon_cap-1); icon[icon_cap-1] = 0; }
            return name[0] ? 0 : -1;
        }
    }
    /* Live Sony CDN over TLS only. No plain-HTTP retry: on jailbroken
     * consoles port 80 is blocked, so the old fallback just burned the
     * connect timeout inside the poll loop / heartbeat path. No baked
     * tables: CUSA code + Sony CDN is the source of truth; callers fall
     * through to pkg-zone / custom.json when offline (v1.1 chain). */
    char path[128];
    if(tmdb_path(titleId, path, sizeof path) != 0){
        log_msg("tmdb: %s is not a valid title id for this lookup", titleId);
        return -1;
    }
    log_msg("tmdb: resolving %s -> https://%s%s", titleId, TMDB_HOST, path);
    static char body[TMDB_BODY_MAX];
    int status = 0;
    int n = https_get_tmdb(path, body, sizeof body, &status);
    if(n > 0) log_msg("tmdb: live via https for %s", titleId);
    if(n <= 0){ log_msg("tmdb: fetch fail status=%d", status); return -1; }
    char iname[128] = "", iicon[256] = "", icat[8] = "";
    if(tmdb_parse_ex(body, (size_t)n, iname, sizeof iname, iicon, sizeof iicon,
                     icat, sizeof icat) != 0){
        log_msg("tmdb: parse fail for %s", titleId);
        return -1;
    }
    strncpy(name, iname, name_cap-1); name[name_cap-1] = 0;
    if(icon && icon_cap){ strncpy(icon, iicon, icon_cap-1); icon[icon_cap-1] = 0; }
    if(s_cache_n < TMDB_CACHE_N){
        strncpy(s_cache[s_cache_n].id, titleId, 15);
        strncpy(s_cache[s_cache_n].name, iname, 127);
        strncpy(s_cache[s_cache_n].icon, iicon, 255);
        strncpy(s_cache[s_cache_n].category, icat, 7);
        s_cache_n++;
    }
    log_msg("name: %s via tmdb%s%s", name,
            icat[0] ? " category=" : "", icat);
    return 0;
}

int tmdb_media_type_for(const char *titleId){
    if(!titleId || !titleId[0]) return 0;
    for(int i = 0; i < s_cache_n; i++){
        if(!strcmp(s_cache[i].id, titleId)){
            if(!strcmp(s_cache[i].category, "gde")) return 3; /* streaming/video app */
            if(!strcmp(s_cache[i].category, "gdn")) return 2; /* music/audio app */
            return 0;
        }
    }
    return 0;
}
