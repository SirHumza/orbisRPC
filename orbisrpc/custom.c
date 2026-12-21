/* custom.c - see custom.h.
 *
 * A community-maintained TITLEID -> name map for apps that pkg-zone does not
 * carry and that no retro prefix covers. Lives in the repo as
 * config/custom.json so contributions are ordinary pull requests.
 *
 * Deliberately mirrors retro.c rather than inventing a second shape:
 *
 *   [ {"id":"ORPC00042","name":"Some App","cover":"https://.../a.png"}, ... ]
 *
 * Two differences from the retro indexes, both intentional:
 *
 *   - No prefix gate. retro_resolve() only runs for known retro prefixes;
 *     this is the final fallback and runs for any unresolved TITLEID, which is
 *     the whole point -- it covers the long tail a prefix list cannot
 *     enumerate.
 *   - Unbounded. retro only ever holds one platform index; this may grow, so
 *     the body is streamed rather than parsed, and CUSTOM_MAX_BYTES caps how
 *     much will ever be pulled so a huge or hostile file cannot stall a poll.
 *
 * Cost note: because there is no prefix gate, every title nothing else can
 * resolve would fetch the file. The body is cached on disk for a day
 * (custom_cache.json) and scanned locally; only an expired cache triggers a
 * network refresh. A miss is never written to games_cache.json, so a bad
 * fetch cannot pin a raw title id.
 */
#include "custom.h"
#include "jsonstr.h"
#include "jsonlite.h"
#include "log.h"
#include <errno.h>
#ifdef ORBISRPC_SDK_PAYLOAD
#include "tls.h"
#include <sys/socket.h>
#include <netdb.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* Host and base path are separate for the same reason as retro.c: DNS and the
 * TLS certificate both need a bare host, never a URL path. */
#define CUSTOM_HOST "raw.githubusercontent.com"
#define CUSTOM_BASE "/SirHumza/orbisRPC/refs/heads/main/config"
#define CUSTOM_PATH CUSTOM_BASE "/custom.json"
#define CUSTOM_DEADLINE_S 25
#define CUSTOM_HDR_MAX 8192
/* Streaming window: a chunk plus a tail big enough to hold any single entry,
 * so a match spanning a chunk boundary survives. */
#define CUSTOM_CHUNK  4096
#define CUSTOM_TAIL   768
/* Ceiling on total body bytes read. The list is expected to stay well under
 * this; the cap exists so a malformed or unexpectedly huge file cannot turn a
 * name lookup into an unbounded download. */
#define CUSTOM_MAX_BYTES (4u*1024u*1024u)

int custom_extract(const char *p, size_t len, const char *pat,
                   char *name, size_t name_cap,
                   char *url, size_t url_cap){
    if(name && name_cap) name[0] = 0;
    if(url && url_cap) url[0] = 0;
    if(!p || !pat) return 0;
    size_t plen = strlen(pat);
    if(plen < 8 || strncmp(pat, "\"id\":\"", 6) || pat[plen - 1] != '"') return 0;
    size_t id_len = plen - 7;
    /* A streaming window need not end in NUL, or contain the surrounding
     * array. Parse complete bounded objects, never borrow the next entry's
     * name/cover when the requested entry omits one. */
    for(size_t start = 0; start < len; start++){
        if(p[start] != '{') continue;
        size_t end = start;
        unsigned depth = 0;
        int quoted = 0, escaped = 0;
        for(; end < len; end++){
            char ch = p[end];
            if(quoted){
                if(escaped) escaped = 0;
                else if(ch == '\\') escaped = 1;
                else if(ch == '"') quoted = 0;
            } else if(ch == '"') quoted = 1;
            else if(ch == '{') depth++;
            else if(ch == '}' && --depth == 0){ end++; break; }
        }
        if(depth || quoted) continue;
        jl_val_t *entry = jl_parse(p + start, end - start);
        if(!entry) continue;
        const jl_val_t *id = jl_obj_get(entry, "id");
        const jl_val_t *nm = jl_obj_get(entry, "name");
        const jl_val_t *cv = jl_obj_get(entry, "cover");
        int found = id && id->type == JL_STRING && strlen(id->str) == id_len &&
                    !memcmp(id->str, pat + 6, id_len) && nm && nm->type == JL_STRING &&
                    nm->str[0] && name && name_cap;
        if(found){
            snprintf(name, name_cap, "%s", nm->str);
            if(cv && cv->type == JL_STRING && url && url_cap)
                snprintf(url, url_cap, "%s", cv->str);
        }
        jl_free(entry);
        if(found) return 1;
        start = end - 1;
    }
    return 0;
}

#ifdef ORBISRPC_SDK_PAYLOAD
#include <sys/stat.h>
#include <time.h>

/* The community list is one small file, but the lookup runs for every title
 * nothing else can name. Fetching it once per miss hammered GitHub (4 MB per
 * poll worst case). Cache the last good body on disk for a day and scan that
 * locally; only refresh on a miss with an expired cache. */
#define CUSTOM_CACHE_PATH "/data/orbisRPC/custom_cache.json"
#define CUSTOM_CACHE_TTL_S (24 * 3600)

static int custom_scan_file(const char *pat, char *name, size_t name_cap,
                            char *url, size_t url_cap){
    struct stat st;
    if(stat(CUSTOM_CACHE_PATH, &st) != 0 || st.st_size <= 0 ||
       st.st_size > (off_t)CUSTOM_MAX_BYTES) return 0;
    time_t now = time(NULL);
    if(now < st.st_mtime || now - st.st_mtime > CUSTOM_CACHE_TTL_S) return 0;
    FILE *f = fopen(CUSTOM_CACHE_PATH, "rb");
    if(!f) return 0;
    char *buf = (char *)malloc((size_t)st.st_size + 1);
    if(!buf){ fclose(f); return 0; }
    size_t rd = fread(buf, 1, (size_t)st.st_size, f);
    fclose(f);
    int hit = 0;
    if(rd == (size_t)st.st_size){
        buf[rd] = 0;
        hit = custom_extract(buf, rd, pat, name, name_cap, url, url_cap);
    }
    free(buf);
    return hit;
}

static void custom_store_file(const char *buf, size_t len){
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s.tmp", CUSTOM_CACHE_PATH);
    FILE *f = fopen(tmp, "wb");
    if(!f) return;
    int ok = (fwrite(buf, 1, len, f) == len);
    if(fclose(f) != 0) ok = 0;
    if(ok) rename(tmp, CUSTOM_CACHE_PATH);
    else remove(tmp);
}

/* Returns 1 hit, 0 miss (complete body fetched and scanned), -1 transport or
 * HTTP failure (cached miss stays usable until TTL expiry). */
static int custom_fetch_scan(const char *pat,
                             char *name, size_t name_cap,
                             char *url, size_t url_cap){
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if(getaddrinfo(CUSTOM_HOST, "443", &hints, &res) != 0 || !res){
        if(res) freeaddrinfo(res);
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if(fd < 0){ freeaddrinfo(res); return -1; }
    struct timeval tv = { .tv_sec = CUSTOM_DEADLINE_S, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if(connect(fd, res->ai_addr, res->ai_addrlen) != 0){
        freeaddrinfo(res); close(fd); return -1;
    }
    freeaddrinfo(res);

    tls_ctx_t *t = tls_start(fd, CUSTOM_HOST);
    if(!t){ close(fd); return -1; }

    char req[512];
    int rl = snprintf(req, sizeof req,
        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Mozilla/5.0\r\n"
        "Accept: application/json\r\nConnection: close\r\n\r\n",
        CUSTOM_PATH, CUSTOM_HOST);
    if(rl <= 0 || rl >= (int)sizeof req || tls_write(t, req, (size_t)rl) < 0){
        tls_free(t); return -1;
    }

    char hdr[CUSTOM_HDR_MAX + 1];
    size_t have = 0, body_at = 0;
    int rc = -1;
    while(have < CUSTOM_HDR_MAX){
        int r = tls_read(t, hdr + have, sizeof hdr - 1 - have);
        if(r <= 0) break;
        have += (size_t)r;
        hdr[have] = 0;
        for(size_t i = 0; i + 4 <= have; i++){
            if(!memcmp(hdr + i, "\r\n\r\n", 4)){ body_at = i + 4; break; }
        }
        if(body_at) break;
    }
    if(!body_at){ tls_free(t); return -1; }
    if(strncmp(hdr, "HTTP/1.1 200", 12) != 0 && strncmp(hdr, "HTTP/2 200", 11) != 0){
        tls_free(t);
        return -1;
    }

    char *body = (char *)malloc(CUSTOM_MAX_BYTES + 1);
    if(!body){ tls_free(t); return -1; }
    size_t blen = have - body_at;
    if(blen > CUSTOM_MAX_BYTES) blen = CUSTOM_MAX_BYTES;
    memcpy(body, hdr + body_at, blen);
    int complete = 1;
    for(;;){
        if(blen >= CUSTOM_MAX_BYTES){ complete = 0; break; }
        int r = tls_read(t, body + blen, CUSTOM_MAX_BYTES - blen);
        if(r <= 0) break;
        blen += (size_t)r;
    }
    tls_free(t);
    body[blen] = 0;
    if(complete && blen > 0) custom_store_file(body, blen);
    rc = custom_extract(body, blen, pat, name, name_cap, url, url_cap) ? 1 : 0;
    free(body);
    return rc;
}
#else /* host test build: no sockets, so the lookup always misses. The pure
       * extraction above stays compiled and is unit-tested. */
static int custom_fetch_scan(const char *pat,
                             char *name, size_t name_cap,
                             char *url, size_t url_cap){
    (void)pat; (void)name_cap; (void)url_cap;
    if(name && name_cap) name[0] = 0;
    if(url && url_cap) url[0] = 0;
    return -1;
}
#endif

int custom_resolve(const char *title_id, char *name, size_t name_cap,
                   char *url, size_t url_cap){
    if(name && name_cap) name[0] = 0;
    if(url && url_cap) url[0] = 0;
    if(!title_id || !title_id[0] || !name || !name_cap) return -1;

    char pat[64];
    int pl = snprintf(pat, sizeof pat, "\"id\":\"%s\"", title_id);
    if(pl <= 0 || pl >= (int)sizeof pat) return -1;

#ifdef ORBISRPC_SDK_PAYLOAD
    if(custom_scan_file(pat, name, name_cap, url, url_cap) == 1){
        log_msg("custom: %s -> %s", title_id, name);
        return 0;
    }
#endif
    if(custom_fetch_scan(pat, name, name_cap, url, url_cap) == 1){
        log_msg("custom: %s -> %s", title_id, name);
        return 0;
    }
    return -1;
}
