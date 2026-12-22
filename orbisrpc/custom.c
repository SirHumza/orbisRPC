/* custom.c - see custom.h.
 *
 * A community-maintained TITLEID -> metadata map for apps that pkg-zone does
 * not carry and that no retro prefix covers. Lives in the repo as
 * config/custom.json so contributions are ordinary pull requests.
 *
 *   [ {"id":"ORPC00042","name":"Some App","cover":"https://.../a.png",
 *      "details":"...", "state":"...", "template":"..."}, ... ]
 *
 * The body is cached on disk for a day (custom_cache.json) and scanned
 * locally. A fresh cache miss returns immediately (no re-download per poll),
 * and a failed refresh backs off for 60s. A miss is never written to
 * games_cache.json, so a bad fetch cannot pin a raw title id.
 */
#include "custom.h"
#include "jsonstr.h"
#include "jsonlite.h"
#include "log.h"
#include "clock.h"
#include "fsutil.h"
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
#define CUSTOM_MAX_BYTES (4u*1024u*1024u)

void custom_entry_clear(custom_entry_t *e){
    if(e) memset(e, 0, sizeof *e);
}

static void copy_json_str(char *dst, size_t cap, const jl_val_t *v){
    if(!dst || cap == 0) return;
    dst[0] = 0;
    if(!v || v->type != JL_STRING || !v->str || v->strlen == 0) return;
    size_t n = v->strlen;
    if(n >= cap) n = cap - 1;
    memcpy(dst, v->str, n);
    dst[n] = 0;
    /* trim trailing whitespace copied from hand-edited JSON */
    while(n > 0 && (dst[n-1] == ' ' || dst[n-1] == '\t' ||
                    dst[n-1] == '\r' || dst[n-1] == '\n')) dst[--n] = 0;
}

int custom_extract_full(const char *p, size_t len, const char *pat,
                        custom_entry_t *out){
    if(out) custom_entry_clear(out);
    if(!p || !pat || !out) return 0;
    size_t plen = strlen(pat);
    if(plen < 8 || strncmp(pat, "\"id\":\"", 6) || pat[plen - 1] != '"') return 0;
    size_t id_len = plen - 7;
    /* A streaming window need not end in NUL, or contain the surrounding
     * array. Parse complete bounded objects, never borrow the next entry's
     * fields when the requested entry omits one. */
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
        int found = id && id->type == JL_STRING && id->str &&
                    id->strlen == id_len &&
                    !memcmp(id->str, pat + 6, id_len) &&
                    nm && nm->type == JL_STRING && nm->str && nm->str[0];
        if(found){
            copy_json_str(out->id, sizeof out->id, id);
            copy_json_str(out->name, sizeof out->name, nm);
            copy_json_str(out->cover, sizeof out->cover, jl_obj_get(entry, "cover"));
            copy_json_str(out->details, sizeof out->details, jl_obj_get(entry, "details"));
            copy_json_str(out->state, sizeof out->state, jl_obj_get(entry, "state"));
            copy_json_str(out->tmpl, sizeof out->tmpl, jl_obj_get(entry, "template"));
        }
        jl_free(entry);
        if(found) return 1;
        start = end - 1;
    }
    return 0;
}

int custom_extract(const char *p, size_t len, const char *pat,
                   char *name, size_t name_cap,
                   char *url, size_t url_cap){
    if(name && name_cap) name[0] = 0;
    if(url && url_cap) url[0] = 0;
    if(!name || name_cap == 0) return 0;
    custom_entry_t e;
    if(!custom_extract_full(p, len, pat, &e)) return 0;
    snprintf(name, name_cap, "%s", e.name);
    if(url && url_cap) snprintf(url, url_cap, "%s", e.cover);
    return 1;
}

/* ---- RAM memo + on-disk cache + network ------------------------------- */
#define CUSTOM_RAM_TTL_S 300
#define CUSTOM_FETCH_BACKOFF_S 60
static custom_entry_t s_memo;
static int s_memo_valid = 0;
static int s_memo_hit = 0;
static int64_t s_memo_at = 0;
#ifdef ORBISRPC_SDK_PAYLOAD
static int64_t s_fetch_backoff_until = 0;
#endif

#ifdef ORBISRPC_SDK_PAYLOAD
#include <sys/stat.h>
#include <time.h>

#define CUSTOM_CACHE_PATH "/data/orbisRPC/custom_cache.json"
#define CUSTOM_CACHE_TTL_S (24 * 3600)

/* 1 hit, 0 fresh-file miss (do not refetch), -1 missing/stale/unreadable. */
static int custom_scan_file(const char *pat, custom_entry_t *out){
    struct stat st;
    if(stat(CUSTOM_CACHE_PATH, &st) != 0 || st.st_size <= 0 ||
       st.st_size > (off_t)CUSTOM_MAX_BYTES) return -1;
    time_t now = time(NULL);
    if(now < st.st_mtime || now - st.st_mtime > CUSTOM_CACHE_TTL_S) return -1;
    FILE *f = fopen(CUSTOM_CACHE_PATH, "rb");
    if(!f) return -1;
    char *buf = (char *)malloc((size_t)st.st_size + 1);
    if(!buf){ fclose(f); return -1; }
    size_t rd = fread(buf, 1, (size_t)st.st_size, f);
    fclose(f);
    int rc = -1;
    if(rd == (size_t)st.st_size){
        buf[rd] = 0;
        rc = custom_extract_full(buf, rd, pat, out) ? 1 : 0;
    }
    free(buf);
    return rc;
}

static void custom_store_file(const char *buf, size_t len){
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s.tmp", CUSTOM_CACHE_PATH);
    FILE *f = fopen(tmp, "wb");
    if(!f) return;
    int ok = (fwrite(buf, 1, len, f) == len);
    if(fflush(f) != 0) ok = 0;
    if(fclose(f) != 0) ok = 0;
    if(ok && orbis_fsync_path(tmp) != 0) ok = 0;
    if(ok) rename(tmp, CUSTOM_CACHE_PATH);
    else remove(tmp);
}

/* Returns 1 hit, 0 miss (complete body fetched and scanned), -1 transport or
 * HTTP failure. */
static int custom_fetch_scan(const char *pat, custom_entry_t *out){
    int64_t now = orbis_mono_s();
    if(s_fetch_backoff_until && now < s_fetch_backoff_until) return -1;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if(getaddrinfo(CUSTOM_HOST, "443", &hints, &res) != 0 || !res){
        if(res) freeaddrinfo(res);
        s_fetch_backoff_until = now + CUSTOM_FETCH_BACKOFF_S;
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if(fd < 0){ freeaddrinfo(res); s_fetch_backoff_until = now + CUSTOM_FETCH_BACKOFF_S; return -1; }
    struct timeval tv = { .tv_sec = CUSTOM_DEADLINE_S, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if(connect(fd, res->ai_addr, res->ai_addrlen) != 0){
        freeaddrinfo(res); close(fd);
        s_fetch_backoff_until = now + CUSTOM_FETCH_BACKOFF_S;
        return -1;
    }
    freeaddrinfo(res);

    tls_ctx_t *t = tls_start(fd, CUSTOM_HOST);
    if(!t){ close(fd); s_fetch_backoff_until = now + CUSTOM_FETCH_BACKOFF_S; return -1; }

    char req[512];
    int rl = snprintf(req, sizeof req,
        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Mozilla/5.0\r\n"
        "Accept: application/json\r\nConnection: close\r\n\r\n",
        CUSTOM_PATH, CUSTOM_HOST);
    if(rl <= 0 || rl >= (int)sizeof req || tls_write(t, req, (size_t)rl) < 0){
        tls_free(t);
        s_fetch_backoff_until = now + CUSTOM_FETCH_BACKOFF_S;
        return -1;
    }

    char hdr[CUSTOM_HDR_MAX + 1];
    size_t have = 0, body_at = 0;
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
    if(!body_at){ tls_free(t); s_fetch_backoff_until = now + CUSTOM_FETCH_BACKOFF_S; return -1; }
    if(strncmp(hdr, "HTTP/1.1 200", 12) != 0 && strncmp(hdr, "HTTP/2 200", 10) != 0){
        tls_free(t);
        s_fetch_backoff_until = now + CUSTOM_FETCH_BACKOFF_S;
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
    int rc = custom_extract_full(body, blen, pat, out) ? 1 : 0;
    free(body);
    return rc;
}
#else /* host test build: no sockets, so the lookup always misses. */
static int custom_scan_file(const char *pat, custom_entry_t *out){
    (void)pat; custom_entry_clear(out);
    return -1;
}
static int custom_fetch_scan(const char *pat, custom_entry_t *out){
    (void)pat; custom_entry_clear(out);
    return -1;
}
#endif

int custom_lookup(const char *title_id, custom_entry_t *out){
    if(out) custom_entry_clear(out);
    if(!title_id || !title_id[0] || !out) return -1;
    char pat[64];
    int pl = snprintf(pat, sizeof pat, "\"id\":\"%s\"", title_id);
    if(pl <= 0 || pl >= (int)sizeof pat) return -1;

    int64_t now = orbis_mono_s();
    if(s_memo_valid && !strcmp(s_memo.id, title_id) &&
       now - s_memo_at <= CUSTOM_RAM_TTL_S){
        if(s_memo_hit){ *out = s_memo; return 0; }
        return -1;
    }
    s_memo_valid = 1;
    s_memo_at = now;
    s_memo_hit = 0;
    custom_entry_clear(&s_memo);
    snprintf(s_memo.id, sizeof s_memo.id, "%s", title_id);

    int rc = custom_scan_file(pat, &s_memo);
    if(rc < 0) rc = custom_fetch_scan(pat, &s_memo);
    if(rc == 1 && s_memo.name[0]){
        s_memo_hit = 1;
        *out = s_memo;
        log_msg("custom: %s -> %s%s", title_id, s_memo.name,
                (s_memo.details[0] || s_memo.state[0] || s_memo.tmpl[0])
                    ? " (+presence override)" : "");
        return 0;
    }
    custom_entry_clear(&s_memo);
    snprintf(s_memo.id, sizeof s_memo.id, "%s", title_id);
    return -1;
}

int custom_lookup_local(const char *title_id, custom_entry_t *out){
    if(out) custom_entry_clear(out);
    if(!title_id || !title_id[0] || !out) return -1;
    char pat[64];
    int pl = snprintf(pat, sizeof pat, "\"id\":\"%s\"", title_id);
    if(pl <= 0 || pl >= (int)sizeof pat) return -1;
    int64_t now = orbis_mono_s();
    if(s_memo_valid && !strcmp(s_memo.id, title_id) &&
       now - s_memo_at <= CUSTOM_RAM_TTL_S)
        return s_memo_hit ? (*out = s_memo, 0) : -1;
    if(custom_scan_file(pat, out) == 1 && out->name[0]) return 0;
    return -1;
}

void custom_prefetch(void){
    custom_entry_t dummy;
    if(custom_scan_file("\"id\":\"__prefetch__\"", &dummy) < 0)
        (void)custom_fetch_scan("\"id\":\"__prefetch__\"", &dummy);
}

int custom_resolve(const char *title_id, char *name, size_t name_cap,
                   char *url, size_t url_cap){
    if(name && name_cap) name[0] = 0;
    if(url && url_cap) url[0] = 0;
    if(!title_id || !title_id[0] || !name || !name_cap) return -1;
    custom_entry_t e;
    if(custom_lookup(title_id, &e) == 0 && e.name[0]){
        snprintf(name, name_cap, "%s", e.name);
        if(url && url_cap) snprintf(url, url_cap, "%s", e.cover);
        return 0;
    }
    return -1;
}
