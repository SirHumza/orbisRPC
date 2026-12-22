/* ws_env.c - see ws_env.h. Pure; no sockets, no TLS. */
#include "ws_env.h"
#include <string.h>
#include <stdio.h>

void ws_env_init(ws_env_t *e){
    if(!e) return;
    memset(e, 0, sizeof *e);
}

/* Tiny JSON lexer that runs across chunks. Captures the string values of
 * d.auth_token and d.qos_token (keys at JSON depth 2) inside a READY frame.
 * The whole frame is scanned: auth_token may arrive before or after
 * qos_token, and both can sit far past the 2 KB envelope window. */
static void scan_token(ws_env_t *e, const unsigned char *p, size_t n){
    for(size_t i = 0; i < n; i++){
        unsigned char c = p[i];
        if(e->in_string){
            if(e->escaped){ e->escaped = 0; e->string_overflow = 1; continue; }
            if(c == '\\'){ e->escaped = 1; continue; }
            if(c != '"'){
                if(e->auth_state == 3){
                    if(e->cap_field == 1){
                        if(e->auth_len + 1 < sizeof e->auth_token)
                            e->auth_token[e->auth_len++] = (char)c;
                        else
                            e->string_overflow = 1;
                    } else if(e->cap_field == 2){
                        if(e->qos_len + 1 < sizeof e->qos_token)
                            e->qos_token[e->qos_len++] = (char)c;
                        else
                            e->string_overflow = 1;
                    }
                } else if(e->string_len + 1 < sizeof e->string){
                    e->string[e->string_len++] = (char)c;
                } else e->string_overflow = 1;
                continue;
            }
            e->in_string = 0;
            if(e->auth_state == 3){
                if(!e->string_overflow){
                    if(e->cap_field == 1 && e->auth_len){
                        e->auth_token[e->auth_len] = 0;
                        e->have_auth_token = 1;
                    } else if(e->cap_field == 2 && e->qos_len){
                        e->qos_token[e->qos_len] = 0;
                        e->have_qos_token = 1;
                    }
                }
                e->auth_state = 0;
                e->cap_field = 0;
            } else if(e->string_depth == 2 && !e->string_overflow){
                if(e->string_len == 10 &&
                   !memcmp(e->string, "auth_token", 10)){
                    e->auth_state = 1;
                    e->cap_field = 1;
                } else if(e->string_len == 9 &&
                          !memcmp(e->string, "qos_token", 9)){
                    e->auth_state = 1;
                    e->cap_field = 2;
                }
            }
            e->string_len = 0;
            e->string_overflow = 0;
            continue;
        }

        if(e->auth_state == 1){
            if(c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
            if(c == ':'){ e->auth_state = 2; continue; }
            e->auth_state = 0;
            e->cap_field = 0;
        } else if(e->auth_state == 2){
            if(c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
            if(c == '"'){
                e->in_string = 1;
                e->auth_state = 3;
                if(e->cap_field == 1) e->auth_len = 0;
                else if(e->cap_field == 2) e->qos_len = 0;
                e->string_overflow = 0;
                continue;
            }
            e->auth_state = 0;
            e->cap_field = 0;
        }

        if(c == '"'){
            e->in_string = 1;
            e->string_depth = e->json_depth;
            e->string_len = 0;
            e->string_overflow = 0;
        } else if(c == '{' || c == '['){
            e->json_depth++;
        } else if((c == '}' || c == ']') && e->json_depth > 0){
            e->json_depth--;
        }
    }
}

/* Copy the value of a depth-1 field out of the retained prefix. A value is
 * returned only once its terminator (closing quote / comma / brace) is
 * buffered, so a field split across chunks is never truncated. */
static size_t copy_field(const char *w, size_t n, const char *key,
                         char *out, size_t out_cap){
    if(!w || !key || !out || out_cap == 0) return 0;
    size_t klen = strlen(key);
    int depth = 0, instr = 0, esc = 0;

    for(size_t i = 0; i < n; i++){
        char c = w[i];
        if(instr){
            if(esc) esc = 0;
            else if(c == '\\') esc = 1;
            else if(c == '"') instr = 0;
            continue;
        }
        if(c == '"'){
            if(depth == 1 && i + klen + 2 <= n &&
               !memcmp(w + i + 1, key, klen) &&
               w[i + 1 + klen] == '"'){
                size_t j = i + klen + 2;
                while(j < n && (w[j] == ' ' || w[j] == '\t')) j++;
                if(j < n && w[j] == ':'){
                    j++;
                    while(j < n && (w[j] == ' ' || w[j] == '\t')) j++;
                    size_t o = 0;
                    int done = 0;
                    if(j < n && w[j] == '"'){
                        j++;
                        while(j < n && o + 1 < out_cap){
                            if(w[j] == '"'){ done = 1; break; }
                            if(w[j] == '\\' && j + 1 < n){
                                if(o + 2 >= out_cap) break;
                                out[o++] = w[j++];
                            }
                            out[o++] = w[j++];
                        }
                    } else {
                        while(j < n && o + 1 < out_cap){
                            if(w[j] == ',' || w[j] == '}'){ done = 1; break; }
                            out[o++] = w[j++];
                        }
                    }
                    if(!done) return 0;
                    out[o] = 0;
                    return o;
                }
            }
            instr = 1;
            continue;
        }
        if(c == '{' || c == '[') depth++;
        else if(c == '}' || c == ']') depth--;
    }
    return 0;
}

void ws_env_feed(ws_env_t *e, const unsigned char *p, size_t n){
    if(!e || !p || n == 0) return;
    scan_token(e, p, n);
    if(e->winlen < WS_ENV_WINDOW){
        size_t room = WS_ENV_WINDOW - e->winlen;
        size_t take = n < room ? n : room;
        memcpy(e->win + e->winlen, p, take);
        e->winlen += take;
    }
    if(!e->have_op && copy_field(e->win, e->winlen, "op", e->op, sizeof e->op))
        e->have_op = 1;
    if(!e->have_s && copy_field(e->win, e->winlen, "s", e->s, sizeof e->s))
        e->have_s = 1;
    if(!e->have_t && copy_field(e->win, e->winlen, "t", e->t, sizeof e->t))
        e->have_t = 1;
}

int ws_env_complete(const ws_env_t *e){
    if(!e) return 0;
    if(e->have_op && e->have_t) return 1;
    return e->winlen >= WS_ENV_WINDOW;
}

int ws_env_is_ready(const ws_env_t *e){
    return e && e->have_op && e->have_t &&
           !strcmp(e->op, "0") && !strcmp(e->t, "READY");
}

int ws_env_take_auth_token(ws_env_t *e, char *out, size_t cap){
    if(!e || !out || cap == 0 || !ws_env_is_ready(e) || !e->have_auth_token)
        return 0;
    size_t n = strlen(e->auth_token);
    if(n >= cap) return -1;
    memcpy(out, e->auth_token, n + 1);
    memset(e->auth_token, 0, sizeof e->auth_token);
    e->have_auth_token = 0;
    return 1;
}

int ws_env_take_qos_token(ws_env_t *e, char *out, size_t cap){
    if(!e || !out || cap == 0 || !ws_env_is_ready(e) || !e->have_qos_token)
        return 0;
    size_t n = strlen(e->qos_token);
    if(n >= cap) return -1;
    memcpy(out, e->qos_token, n + 1);
    memset(e->qos_token, 0, sizeof e->qos_token);
    e->have_qos_token = 0;
    return 1;
}

size_t ws_env_render(const ws_env_t *e, char *out, size_t cap){
    if(!e || !out || cap == 0) return 0;
    char tmp[192];
    size_t t = 0;
    tmp[0] = 0;
    /* The braces are load-bearing: discord.c's top_val() reads keys at
     * depth 1, so the rendered envelope must be a complete object. */
    if(!e->have_op && !e->have_s && !e->have_t) return 0;

    if(e->have_op && t + 24 < sizeof tmp)
        t += (size_t)snprintf(tmp + t, sizeof tmp - t, "{\"op\":%s,", e->op);
    else
        t += (size_t)snprintf(tmp + t, sizeof tmp - t, "{");
    if(e->have_s && t + 24 < sizeof tmp)
        t += (size_t)snprintf(tmp + t, sizeof tmp - t, "\"s\":%s,", e->s);
    if(e->have_t && t + 80 < sizeof tmp)
        t += (size_t)snprintf(tmp + t, sizeof tmp - t, "\"t\":\"%s\",", e->t);
    if(t == 0) return 0;
    if(tmp[t - 1] == ',') t--;
    if(t + 2 >= sizeof tmp) return 0;
    tmp[t++] = '}';
    if(t >= cap) return 0;
    memcpy(out, tmp, t);
    out[t] = 0;
    return t;
}
