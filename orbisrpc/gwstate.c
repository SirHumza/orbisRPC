/* gwstate.c - see gwstate.h. */
#include "gwstate.h"
#include "discord.h"
#include "jsonlite.h"
#include "log.h"
#include "fsutil.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

uint64_t gw_token_hash(const char *token){
    uint64_t h = 1469598103934665603ULL;
    if(!token) token = "";
    for(const unsigned char *p = (const unsigned char *)token; *p; p++){
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

void gw_state_defaults(gw_state_t *s){
    if(!s) return;
    memset(s, 0, sizeof *s);
}

static int safe_printable(const char *s, size_t maxlen){
    if(!s) return 0;
    size_t n = strlen(s);
    if(n == 0 || n >= maxlen) return 0;
    for(size_t i = 0; i < n; i++){
        unsigned char c = (unsigned char)s[i];
        if(c <= 0x20 || c > 0x7e) return 0;
    }
    return 1;
}

static int safe_qos(const char *s){
    if(!s) return 0;
    size_t n = strlen(s);
    if(n == 0 || n >= WS_ENV_QOS_TOKEN_CAP) return 0;
    for(size_t i = 0; i < n; i++){
        unsigned char c = (unsigned char)s[i];
        if(!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
             (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=' ||
             c == '-' || c == '_'))
            return 0;
    }
    return 1;
}

static int safe_installation_id(const char *s){
    if(!s || !safe_printable(s, 64)) return 0;
    size_t n = strlen(s);
    if(n < 8 || n >= 64) return 0;
    for(size_t i = 0; i < n; i++){
        unsigned char c = (unsigned char)s[i];
        if(!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
             (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

int gw_state_ensure_installation(gw_state_t *s){
    if(!s) return 0;
    if(safe_installation_id(s->installation_id)) return 0;
    discord_make_uuid(s->installation_id);
    return 1;
}

const char *gw_state_qos_for_token(const gw_state_t *s, const char *token){
    if(!s || !token || !token[0] || !s->qos_token[0]) return NULL;
    if(!s->token_hash) return NULL;
    if(s->token_hash != gw_token_hash(token)) return NULL;
    return s->qos_token;
}

int gw_state_load(const char *path, gw_state_t *s){
    if(!path || !s) return -1;
    gw_state_t next;
    gw_state_defaults(&next);
    gw_state_defaults(s); /* failed load always leaves defaults, never stale state */
    FILE *f = fopen(path, "rb");
    if(!f) return -1;
    if(fseek(f, 0, SEEK_END) != 0){ fclose(f); return -1; }
    long sz = ftell(f);
    if(sz <= 0 || sz > 8192 || fseek(f, 0, SEEK_SET) != 0){
        fclose(f);
        return -1;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if(!buf){ fclose(f); return -1; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if(n != (size_t)sz){ free(buf); return -1; }
    buf[n] = 0;
    jl_val_t *root = jl_parse(buf, n);
    free(buf);
    if(!root || root->type != JL_OBJECT){
        jl_free(root);
        return -1;
    }
    const jl_val_t *v = jl_obj_get(root, "installation_id");
    if(v && v->type == JL_STRING && v->str &&
       safe_printable(v->str, sizeof next.installation_id))
        strncpy(next.installation_id, v->str, sizeof next.installation_id - 1);
    v = jl_obj_get(root, "qos_token");
    if(v && v->type == JL_STRING && v->str && safe_qos(v->str))
        strncpy(next.qos_token, v->str, sizeof next.qos_token - 1);
    v = jl_obj_get(root, "token_hash");
    if(v && v->type == JL_STRING && v->str){
        uint64_t h = 0;
        int ok = 1, digits = 0;
        for(const char *q = v->str; *q; q++){
            unsigned char c = (unsigned char)*q;
            unsigned d;
            if(c >= '0' && c <= '9') d = (unsigned)(c - '0');
            else if(c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
            else if(c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
            else { ok = 0; break; }
            h = (h << 4) | d;
            digits++;
        }
        if(ok && digits > 0 && digits <= 16) next.token_hash = h;
    }
    jl_free(root);
    *s = next;
    return 0;
}

int gw_state_save(const char *path, const gw_state_t *s){
    if(!path || !s) return -1;
    jl_val_t *r = jl_new_object();
    if(!r) return -1;
    jl_obj_set(r, "installation_id", jl_new_string(s->installation_id));
    jl_obj_set(r, "qos_token", jl_new_string(s->qos_token));
    char hx[32];
    snprintf(hx, sizeof hx, "%016llx", (unsigned long long)s->token_hash);
    jl_obj_set(r, "token_hash", jl_new_string(hx));
    char *json = jl_stringify(r);
    jl_free(r);
    if(!json) return -1;
    char tmp[512];
    int tn = snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if(tn <= 0 || (size_t)tn >= sizeof tmp){ free(json); return -1; }
    FILE *f = fopen(tmp, "wb");
    if(!f){ free(json); return -1; }
    int ok = (fputs(json, f) >= 0) && (fflush(f) == 0);
    if(fclose(f) != 0) ok = 0;
    if(ok && orbis_fsync_path(tmp) != 0) ok = 0;
    free(json);
    if(!ok || rename(tmp, path) != 0){
        remove(tmp);
        return -1;
    }
    return 0;
}
