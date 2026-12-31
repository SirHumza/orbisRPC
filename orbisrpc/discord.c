/* discord.c - Discord gateway client using a USER SESSION token.
 *
 * Flow: TLS websocket -> HELLO(op10) -> IDENTIFY(op2) -> READY(dispatch) ->
 * presence updates (op3) + heartbeats (op1/op11).
 *
 * Fresh IDENTIFY per connection (no RESUME): the identify budget is 1000/24h,
 * far above our reconnect rate, and skipping RESUME removes session-state
 * bookkeeping entirely. Close frames are parsed so a rejected token
 * (close 4004) is reported as fatal instead of looping forever.
 */
#include "discord.h"
#include "ws_frame.h"
#include "clock.h"
#include "b64.h"
#include "log.h"
#include "notify.h"
#include "art.h"
#include "jsonlite.h"
#include "detect.h"
#include "cfg.h"
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <limits.h>

#define GW_HOST "gateway.discord.gg"
#define GW_PORT 443
#define GW_PATH "/?v=9&encoding=json"

static void make_key(char *out){
    unsigned char b[16];
    memset(b, 0, sizeof b);
    int fd=open("/dev/urandom",O_RDONLY);
    if(fd>=0){
        size_t got = 0;
        while(got < sizeof b){
            long r = read(fd, (char *)b + got, sizeof b - got);
            if(r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
        if(got < sizeof b){
            /* short read: mix time in rather than leaving stack bytes */
            uint32_t t = (uint32_t)time(NULL);
            for(size_t i = got; i < sizeof b; i++, t = t*1664525u + 1013904223u)
                b[i] ^= (unsigned char)(t >> 24);
        }
    }
    else { for(int i=0;i<16;i++) b[i]=(unsigned char)(time(NULL)+i*7); }
    b64_encode(b,16,out);
}

static uint32_t random_u32(void){
    uint32_t value = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if(fd >= 0){
        size_t got = 0;
        while(got < sizeof value){
            long n = read(fd, (char *)&value + got, sizeof value - got);
            if(n <= 0) break;
            got += (size_t)n;
        }
        close(fd);
        if(got == sizeof value) return value;
    }
    /* Jitter is not a secret; monotonic time gives a safe fallback. */
    return (uint32_t)time(NULL) ^ (uint32_t)orbis_mono_s() * 2654435761u;
}

/* Gateway events live INSIDE the JSON text payload ("op":N) — not in the
 * WebSocket frame header (1=text, 8=close, 9=ping). Scan top-level keys
 * with string-awareness so a nested `"op":` inside a string value can't
 * spoof the event type. Works on truncated buffers too (op/s/t sit at the
 * payload prefix, while the megabyte-long "d" blob may be cut off). */
static const char *top_val(const char *json, size_t len, const char *key){
    size_t kl = strlen(key);
    int depth = 0, instr = 0, esc = 0;
    for(size_t i = 0; i < len; i++){
        char c = json[i];
        if(instr){
            if(esc) esc = 0;
            else if(c == '\\') esc = 1;
            else if(c == '"') instr = 0;
            continue;
        }
        if(c == '"'){
            /* possible key: must be at depth 1 followed by optional ws + ':' */
            size_t j = i + 1, k = 0;
            while(j < len && k < kl && json[j] == key[k]){ j++; k++; }
            if(k == kl && j < len && json[j] == '"'){
                j++;
                while(j < len && (json[j]==' '||json[j]=='\t')) j++;
                if(j < len && json[j] == ':'){
                    if(depth == 1) return json + j + 1;
                    /* nested same-name key: skip its string opener below */
                    i = j; continue;
                }
            }
            instr = 1; continue;
        }
        if(c == '{' || c == '[') depth++;
        else if(c == '}' || c == ']') depth--;
    }
    return NULL;
}
static int gw_op(const char *json, size_t len){
    const char *v = top_val(json, len, "op");
    if(!v) return -1;
    while(v < json+len && (*v==' '||*v=='\t')) v++;
    if(v >= json+len || *v<'0' || *v>'9') return -1;
    int op = 0;
    while(v < json+len && *v>='0' && *v<='9'){
        int digit = *v++ - '0';
        if(op > (INT_MAX - digit) / 10) return -1;
        op = op*10 + digit;
    }
    if(v < json+len && *v != ',' && *v != '}' && *v != ' ' &&
       *v != '\t' && *v != '\r' && *v != '\n') return -1;
    return op;
}
static void gw_seq(discord_t *d, const char *json, size_t len){
    if(!d) return;
    const char *v = top_val(json, len, "s");
    if(!v) return;
    while(v < json+len && (*v==' '||*v=='\t')) v++;
    if(v >= json+len || *v<'0' || *v>'9') return; /* null or missing: not a seq */
    int s = 0;
    while(v < json+len && *v>='0' && *v<='9'){
        int digit = *v++ - '0';
        if(s > (INT_MAX - digit) / 10) return;
        s = s*10 + digit;
    }
    if(v < json+len && *v != ',' && *v != '}' && *v != ' ' &&
       *v != '\t' && *v != '\r' && *v != '\n') return;
    d->seq = s;
}
static int is_ready(const char *json, size_t len){
    const char *v = top_val(json, len, "t");
    if(!v) return 0;
    while(v < json+len && (*v==' '||*v=='\t')) v++;
    return (size_t)(json+len-v) >= 7 && !memcmp(v, "\"READY\"", 7);
}

static int valid_gateway_json(const char *json){
    jl_val_t *v = jl_parse(json, strlen(json));
    int valid = v && v->type == JL_OBJECT;
    jl_free(v);
    return valid;
}

/* recv one frame with a deadline; -4 = timed out. Skipped oversized frames
 * (-3) are logged and retried transparently. */
static int rx_frame(discord_t *d, char *buf, size_t cap, int *op, int *fin, int64_t deadline){
    for(;;){
        int nr=ws_recv_frame(&d->ws,buf,cap,op,fin);
        if(nr==-3){
            log_msg("skipped oversized gateway frame");
            if(orbis_mono_s()>deadline) return -4;
            usleep(50000);
            continue;
        }
        if(nr!=0) return nr;
        if(orbis_mono_s()>deadline) return -4;
        usleep(50000);
    }
}

static int close_status_payload(const char *buf, int len, unsigned *code){
    return ws_close_payload_valid((const unsigned char *)buf, (size_t)len,
                                  code);
}

int discord_close_code_rc(unsigned code){
    if(code == 4004) return -2;
    /* 4010 invalid shard, 4011 sharding required, 4012 invalid API version,
     * 4013 invalid intent(s), 4014 disallowed intent(s): permanent. */
    if(code >= 4010 && code <= 4014) return -5;
    if(code == 4008) return -4; /* rate limited: back off before retry */
    /* 4000-4003/4005/4007/4009 and normal closures: reconnect fresh. */
    return -1;
}

/* Session identifiers a real desktop client generates: a random UUID v4
 * per process launch (client_launch_id) and a persisted per-install UUID
 * (installation_id). */
static char s_launch_id[37];
static char s_install_id[64];

static char s_hb_session_id[37];
static int64_t s_hb_session_mono;
static int64_t s_hb_session_started_ms;

static void hb_session_refresh(void){
    int64_t now = orbis_mono_s();
    if(!s_hb_session_id[0] || now < s_hb_session_mono ||
       now - s_hb_session_mono > 30 * 60){
        discord_make_uuid(s_hb_session_id);
        s_hb_session_started_ms = (int64_t)time(NULL) * 1000;
        s_hb_session_mono = now;
    }
}

const char *discord_hb_session_id(void){
    hb_session_refresh();
    return s_hb_session_id;
}

int64_t discord_hb_session_started_ms(void){
    hb_session_refresh();
    return s_hb_session_started_ms;
}

const char *discord_launch_id(void){
    if(!s_launch_id[0]) discord_make_uuid(s_launch_id);
    return s_launch_id;
}

const char *discord_installation_id(void){
    return s_install_id;
}

void discord_make_uuid(char out[37]){
    unsigned char b[16];
    memset(b, 0, sizeof b);
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if(fd >= 0){
        while(got < sizeof b){
            long r = read(fd, (char *)b + got, sizeof b - got);
            if(r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
    }
    if(got < sizeof b){
        /* Short read or no urandom: fill the rest from the time-mixed
         * fallback so a UUID is never all-zero. */
        uint32_t t = random_u32();
        for(size_t i = got; i < sizeof b; i++, t = t*1664525u + 1013904223u)
            b[i] = (unsigned char)(t >> 24);
    }
    b[6] = (unsigned char)((b[6] & 0x0F) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3F) | 0x80);
    static const char hex[] = "0123456789abcdef";
    int p = 0;
    for(int i = 0; i < 16; i++){
        if(i == 4 || i == 6 || i == 8 || i == 10) out[p++] = '-';
        out[p++] = hex[b[i] >> 4];
        out[p++] = hex[b[i] & 0x0F];
    }
    out[p] = 0;
}

static void id_copy(char *dst, size_t cap, const char *src, const char *def){
    const char *v = (src && src[0]) ? src : def;
    if(!dst || cap == 0) return;
    if(!v) v = "";
    snprintf(dst, cap, "%s", v);
}

void discord_identity_resolve(discord_web_identity_t *out){
    if(!out) return;
    memset(out, 0, sizeof *out);
    id_copy(out->browser, sizeof out->browser, g_cfg.web_browser, DISCORD_WEB_BROWSER);
    id_copy(out->os, sizeof out->os, g_cfg.web_os, DISCORD_WEB_OS);
    id_copy(out->browser_version, sizeof out->browser_version,
            g_cfg.web_browser_version, DISCORD_WEB_BROWSER_VERSION);
    id_copy(out->os_version, sizeof out->os_version,
            g_cfg.web_os_version, DISCORD_WEB_OS_VERSION);
    id_copy(out->user_agent, sizeof out->user_agent,
            g_cfg.web_user_agent, DISCORD_WEB_UA);
    id_copy(out->sec_ch_ua, sizeof out->sec_ch_ua,
            g_cfg.web_sec_ch_ua, DISCORD_WEB_SEC_CH_UA);
    id_copy(out->locale, sizeof out->locale, g_cfg.web_locale, DISCORD_WEB_LOCALE);
    id_copy(out->timezone, sizeof out->timezone, g_cfg.web_timezone, DISCORD_WEB_TIMEZONE);
    id_copy(out->accept_language, sizeof out->accept_language,
            g_cfg.web_accept_language, DISCORD_WEB_ACCEPT_LANGUAGE);
    if(strstr(out->os, "Mac")) id_copy(out->sec_ch_platform, sizeof out->sec_ch_platform, "macOS", "macOS");
    else if(strstr(out->os, "Windows")) id_copy(out->sec_ch_platform, sizeof out->sec_ch_platform, "Windows", "Windows");
    else if(strstr(out->os, "Linux")) id_copy(out->sec_ch_platform, sizeof out->sec_ch_platform, "Linux", "Linux");
    else id_copy(out->sec_ch_platform, sizeof out->sec_ch_platform, out->os, "macOS");
    out->client_build = g_cfg.web_client_build > 0 ? g_cfg.web_client_build : DISCORD_CLIENT_BUILD;
}

/* QosToken protobuf wrapping:
 *   message QosToken { ClientProvidedQosData client_provided = 1;
 *                      DerivedQosData derived = 2; }
 *   message ClientProvidedQosData { bool is_active = 1; }
 * READY.qos_token is base64(DerivedQosData). IDENTIFY carries base64 of the
 * wrapped QosToken, exactly as the official client builds it. */
int discord_wrap_qos_token(const char *derived_b64, int active,
                           char *out, size_t cap){
    if(!derived_b64 || !derived_b64[0] || !out || cap == 0) return -1;
    if(strlen(derived_b64) >= WS_ENV_QOS_TOKEN_CAP) return -1;
    unsigned char raw[WS_ENV_QOS_TOKEN_CAP];
    int raw_len = b64_decode(derived_b64, raw, sizeof raw);
    if(raw_len <= 0) return -1;
    unsigned char wrapped[WS_ENV_QOS_TOKEN_CAP + 16];
    size_t w = 0;
    /* field 1, length-delimited: ClientProvidedQosData{is_active} */
    wrapped[w++] = 0x0a;
    wrapped[w++] = 0x02;
    wrapped[w++] = 0x08;
    wrapped[w++] = active ? 0x01 : 0x00;
    /* field 2, length-delimited: DerivedQosData bytes verbatim */
    wrapped[w++] = 0x12;
    size_t rl = (size_t)raw_len;
    do {
        unsigned char b = (unsigned char)(rl & 0x7f);
        rl >>= 7;
        if(rl) b |= 0x80;
        wrapped[w++] = b;
    } while(rl);
    if(w + (size_t)raw_len > sizeof wrapped) return -1;
    memcpy(wrapped + w, raw, (size_t)raw_len);
    w += (size_t)raw_len;
    size_t need = 4 * ((w + 2) / 3) + 1;
    if(need > cap) return -1;
    b64_encode(wrapped, w, out);
    return 0;
}

jl_val_t *discord_build_super_properties(void){
    discord_web_identity_t id;
    discord_identity_resolve(&id);
    jl_val_t *pp = jl_new_object();
    if(!pp) return NULL;
    jl_obj_set(pp,"os",jl_new_string(id.os));
    jl_obj_set(pp,"browser",jl_new_string(id.browser));
    jl_obj_set(pp,"device",jl_new_string(""));
    jl_obj_set(pp,"device_model_name",jl_new_string(""));
    jl_obj_set(pp,"system_locale",jl_new_string(id.locale));
    jl_obj_set(pp,"has_client_mods",jl_new_bool(1));
    jl_obj_set(pp,"referrer",jl_new_string(""));
    jl_obj_set(pp,"referring_domain",jl_new_string(""));
    jl_obj_set(pp,"referrer_current",jl_new_string(""));
    jl_obj_set(pp,"referring_domain_current",jl_new_string(""));
    jl_obj_set(pp,"browser_user_agent",jl_new_string(id.user_agent));
    jl_obj_set(pp,"browser_version",jl_new_string(id.browser_version));
    jl_obj_set(pp,"os_version",jl_new_string(id.os_version));
    jl_obj_set(pp,"release_channel",jl_new_string("stable"));
    jl_obj_set(pp,"client_build_number",jl_new_int(id.client_build));
    jl_obj_set(pp,"client_event_source",jl_new_null());
    jl_obj_set(pp,"client_launch_id",jl_new_string(discord_launch_id()));
    jl_obj_set(pp,"client_heartbeat_session_id",jl_new_string(discord_hb_session_id()));
    jl_obj_set(pp,"client_app_state",jl_new_string("focused"));
    return pp;
}

jl_val_t *discord_build_identify_ex(const char *token,
                                    const char *qos_token,
                                    const char *installation_id){
    if(!token || !token[0]) return NULL;
    char inst_id[64];
    if(installation_id && installation_id[0] &&
       strlen(installation_id) < sizeof inst_id){
        int ok = 1;
        for(const char *q = installation_id; *q; q++){
            unsigned char c = (unsigned char)*q;
            if(c <= 0x20 || c > 0x7e){ ok = 0; break; }
        }
        if(ok) strcpy(inst_id, installation_id);
        else discord_make_uuid(inst_id);
    } else {
        discord_make_uuid(inst_id);
    }
    jl_val_t *root=jl_new_object();
    if(!root) return NULL;
    jl_obj_set(root,"op",jl_new_int(2));
    jl_val_t *dd=jl_new_object();
    if(!dd){ jl_free(root); return NULL; }
    jl_obj_set(dd,"token",jl_new_string(token));
    if(!jl_obj_get(dd,"token")){ jl_free(dd); jl_free(root); return NULL; }
    /* Mirror the current Discord web-client IDENTIFY: getSuperProperties()
     * plus client_app_state, is_fast_connect, gateway_connect_reasons and
     * installation_id. qos_token is emitted only when the gateway
     * previously issued one for this token. */
    jl_obj_set(dd,"capabilities",jl_new_int((int)DISCORD_GW_CAPABILITIES));
    jl_val_t *pp=discord_build_super_properties();
    if(!pp){ jl_free(dd); jl_free(root); return NULL; }
    jl_obj_set(pp,"is_fast_connect",jl_new_bool(0));
    jl_obj_set(pp,"gateway_connect_reasons",jl_new_string("AppSkeleton"));
    jl_obj_set(pp,"installation_id",jl_new_string(inst_id));
    jl_obj_set(dd,"properties",pp);
    jl_val_t *cs=jl_new_object();
    if(!cs){ jl_free(dd); jl_free(root); return NULL; }
    jl_obj_set(cs,"guild_versions",jl_new_object());
    jl_obj_set(dd,"client_state",cs);
    jl_obj_set(dd,"compress",jl_new_bool(0));
    jl_val_t *pr=jl_new_object();
    if(!pr){ jl_free(dd); jl_free(root); return NULL; }
    jl_obj_set(pr,"status",jl_new_string("online"));
    jl_obj_set(pr,"since",jl_new_int(0));
    jl_obj_set(pr,"activities",jl_new_array());
    jl_obj_set(pr,"afk",jl_new_bool(0));
    jl_obj_set(dd,"presence",pr);
    if(qos_token && qos_token[0])
        jl_obj_set(dd,"qos_token",jl_new_string(qos_token));
    jl_obj_set(root,"d",dd);
    return root;
}

jl_val_t *discord_build_identify(const char *token){
    return discord_build_identify_ex(token, NULL, NULL);
}

jl_val_t *discord_build_heartbeat(int seq){
    jl_val_t *root = jl_new_object();
    if(!root) return NULL;
    /* Current web client heartbeat: op 40 QOS_HEARTBEAT with
     * {seq, qos:{active, ver:32, reasons}}. The legacy op 1 is gone from
     * the web bundle; the gateway still acks this with op 11. */
    jl_obj_set(root, "op", jl_new_int(40));
    jl_val_t *dd = jl_new_object();
    jl_val_t *qos = jl_new_object();
    if(!dd || !qos){ jl_free(dd); jl_free(qos); jl_free(root); return NULL; }
    jl_obj_set(dd, "seq", seq > 0 ? jl_new_int(seq) : jl_new_null());
    jl_obj_set(qos, "active", jl_new_bool(1));
    jl_obj_set(qos, "ver", jl_new_int(32));
    jl_val_t *reasons = jl_new_array();
    jl_arr_push(reasons, jl_new_string("foregrounded"));
    jl_obj_set(qos, "reasons", reasons);
    jl_obj_set(dd, "qos", qos);
    jl_obj_set(root, "d", dd);
    return root;
}

static int time_spent_send(discord_t *d){
    jl_val_t *root = jl_new_object();
    jl_val_t *dd = jl_new_object();
    if(!root || !dd){ jl_free(root); jl_free(dd); return -1; }
    jl_obj_set(root, "op", jl_new_int(41));
    jl_obj_set(dd, "initialization_timestamp", jl_new_int(discord_hb_session_started_ms()));
    jl_obj_set(dd, "session_id", jl_new_string(discord_hb_session_id()));
    jl_obj_set(dd, "client_launch_id", jl_new_string(discord_launch_id()));
    jl_obj_set(root, "d", dd);
    char *s = jl_stringify(root);
    jl_free(root);
    if(!s) return -1;
    int rc = ws_send_text(&d->ws, s, strlen(s));
    free(s);
    return rc < 0 ? -1 : 0;
}

static int send_identify(discord_t *d, const char *token){
    jl_val_t *root=discord_build_identify_ex(token, d->qos_token,
                                             d->installation_id);
    if(!root) return -1;
    char *s=jl_stringify(root); jl_free(root);
    if(!s) return -1;
    int rc = ws_send_text(&d->ws,s,strlen(s));
    free(s);
    return rc < 0 ? -1 : 0;
}

static int heartbeat_send(discord_t *d, int64_t now);

int discord_connect(discord_t *d, const char *token,
                    const char *qos_derived, const char *installation_id){
    if(!d) return -1;
    memset(d,0,sizeof(*d));
    if(!token || !token[0]) return -1;
    if(strlen(token) >= sizeof d->token){
        log_msg("discord: credential exceeds session capacity");
        return -1;
    }
    strncpy(d->token, token, sizeof d->token-1);
    d->token[sizeof d->token-1] = 0;
    if(installation_id && installation_id[0]){
        if(strlen(installation_id) >= sizeof d->installation_id){
            log_msg("discord: installation id exceeds capacity");
            return -1;
        }
        strncpy(d->installation_id, installation_id,
                sizeof d->installation_id - 1);
        d->installation_id[sizeof d->installation_id - 1] = 0;
    } else {
        discord_make_uuid(d->installation_id);
    }
    strncpy(s_install_id, d->installation_id, sizeof s_install_id - 1);
    s_install_id[sizeof s_install_id - 1] = 0;
    if(qos_derived && qos_derived[0]){
        if(discord_wrap_qos_token(qos_derived, 1, d->qos_token,
                                  sizeof d->qos_token) == 0)
            log_msg("discord: stored QoS token included in identify");
        else
            log_msg("WARN: stored QoS token unusable; omitting from identify");
    }
    char key[64]=""; make_key(key);
    discord_web_identity_t id;
    discord_identity_resolve(&id);
    int rc=ws_connect_ex(&d->ws, GW_HOST, GW_PORT, GW_PATH, key,
                         id.user_agent, id.sec_ch_ua,
                         id.accept_language, id.sec_ch_platform);
    if(rc){ log_msg("ws connect fail %d",rc); return -1; }
    d->connected=1;
    int64_t now=orbis_mono_s();
    d->last_heartbeat=now; d->last_ack=now;
    /* HELLO (text frame carrying {"op":10,...}) */
    char buf[2048]; int op=0,fin=0;
    int nr=rx_frame(d,buf,sizeof buf,&op,&fin,now+15);
    if(nr==-4){ log_msg("no HELLO (timeout)"); ws_close(&d->ws); d->connected=0; return -1; }
    if(nr<=0 || op!=1){
        log_msg("no HELLO (nr=%d op=%d)",nr,op);
        ws_close(&d->ws); d->connected=0;
        return -1;
    }
    jl_val_t *h=jl_parse(buf,nr);
    if(h){
        const jl_val_t *dd=jl_obj_get(h,"d");
        if(dd){
            const jl_val_t *hi=jl_obj_get(dd,"heartbeat_interval");
            if(hi&&hi->type==JL_NUMBER && hi->num >= 0.0 &&
               hi->num <= (double)INT_MAX)
                d->hb_interval_ms=(int64_t)hi->num;
        }
        jl_free(h);
    }
    if(!d->hb_interval_ms) d->hb_interval_ms=45000;
    if(d->hb_interval_ms < 5000){
        log_msg("discord: hb_interval %lldms suspiciously small; clamping to 5000",
                (long long)d->hb_interval_ms);
        d->hb_interval_ms = 5000;
    }
    {
        long hb_s = (long)(d->hb_interval_ms / 1000);
        long fire = hb_s > 3 ? hb_s - 2 : hb_s;
        long jitter = hb_s > 0 ? (long)(random_u32() % (uint32_t)hb_s) : 0;
        d->last_heartbeat = orbis_mono_s() + jitter - fire;
    }
    if(send_identify(d, token) < 0){
        log_msg("discord: identify send failed");
        ws_close(&d->ws); d->connected=0;
        return -1;
    }
    log_msg("discord: identify sent, hb=%llds",(long long)(d->hb_interval_ms/1000));
    /* READY confirms the token was accepted. `op` is the WebSocket frame
     * type; the gateway event is JSON inside — parse it, don't switch on it. */
    int64_t dl=orbis_mono_s()+20;
    for(;;){
        nr=rx_frame(d,buf,sizeof buf,&op,&fin,dl);
        if(nr==-4){ log_msg("no READY after identify (timeout)"); break; }
        if(nr<=0){ log_msg("no READY after identify (nr=%d)",nr); break; }
        if(op==8){
            if(!fin){ log_msg("fragmented close; reconnecting"); ws_close(&d->ws); d->connected=0; return -1; }
            unsigned code = 0;
            if(!close_status_payload(buf, nr, &code)){
                log_msg("malformed close payload (len %d); reconnecting", nr);
                ws_close(&d->ws); d->connected=0; return -1;
            }
            log_msg("gateway closed during auth: %u",code);
            ws_close(&d->ws); d->connected=0;
            return discord_close_code_rc(code);
        }
        if(op==9){
            if(ws_pong(&d->ws, (const unsigned char *)buf, (size_t)nr) < 0){
                log_msg("websocket PONG send failed during auth");
                ws_close(&d->ws); d->connected=0; return -1;
            }
            continue;
        }
        if(op!=1) continue;
        if(!valid_gateway_json(buf)){
            log_msg("malformed gateway JSON during auth");
            break;
        }
        int go = gw_op(buf, (size_t)nr);
        if(go==1){
            if(heartbeat_send(d, orbis_mono_s()) < 0){
                log_msg("requested heartbeat send failed during auth");
                ws_close(&d->ws); d->connected=0; return -1;
            }
            continue;
        }
        if(go==7){
            log_msg("gateway requested reconnect during auth");
            ws_close(&d->ws); d->connected=0; return -1;
        }
        if(go==9){
            log_msg("gateway invalid session during auth");
            ws_close(&d->ws); d->connected=0; return -3;
        }
        if(go==11){ d->last_ack=orbis_mono_s(); continue; }
        if(go==0 && is_ready(buf, (size_t)nr)){
            gw_seq(d, buf, (size_t)nr);
            /* The envelope is reported as soon as op/s/t are known, while
             * the rest of the (multi-megabyte) READY body is still draining.
             * Finish the drain now so READY.auth_token/qos_token are
             * captured before the daemon persists them and before any REST
             * call reuses a token the server may already have rotated. */
            int64_t drain_dl = orbis_mono_s() + 25;
            while(d->ws.env_active || d->ws.skip_left){
                int dop = 0, dfin = 0;
                int dr = ws_recv_frame(&d->ws, buf, sizeof buf, &dop, &dfin);
                if(dr == -1 || dr == -2){
                    log_msg("READY drain failed (%d)", dr);
                    ws_close(&d->ws); d->connected=0;
                    return -1;
                }
                if(dr == 0){
                    /* 0 means either "no bytes yet" or "drain just finished";
                     * the loop condition distinguishes the two. */
                    if(d->ws.env_active || d->ws.skip_left){
                        if(orbis_mono_s() > drain_dl){
                            log_msg("no READY drain completion (timeout)");
                            ws_close(&d->ws); d->connected=0;
                            return -1;
                        }
                        usleep(20000);
                    }
                    continue;
                }
                if(dr > 0 && dop == 8){
                    unsigned code = 0;
                    if(close_status_payload(buf, dr, &code))
                        log_msg("gateway closed during READY drain: %u", code);
                    ws_close(&d->ws); d->connected=0;
                    return discord_close_code_rc(code);
                }
                if(dr > 0 && dop == 9){
                    /* PING during the drain still needs an immediate PONG. */
                    if(ws_pong(&d->ws, (const unsigned char *)buf,
                               (size_t)dr) < 0){
                        log_msg("websocket PONG send failed during READY drain");
                        ws_close(&d->ws); d->connected=0;
                        return -1;
                    }
                    continue;
                }
                if(dr > 0 && dop == 1 && valid_gateway_json(buf)){
                    int go = gw_op(buf, (size_t)dr);
                    if(go == 1){
                        if(heartbeat_send(d, orbis_mono_s()) < 0){
                            log_msg("requested heartbeat failed during READY drain");
                            ws_close(&d->ws); d->connected=0;
                            return -1;
                        }
                    } else if(go == 7){
                        log_msg("gateway requested reconnect during READY drain");
                        ws_close(&d->ws); d->connected=0;
                        return -1;
                    } else if(go == 9){
                        log_msg("gateway invalid session during READY drain");
                        ws_close(&d->ws); d->connected=0;
                        return -3;
                    } else if(go == 0){
                        gw_seq(d, buf, (size_t)dr);
                    }
                }
            }
            if(d->ws.rotated_token[0])
                log_msg("discord: READY carried a rotated auth_token");
            if(d->ws.rotated_qos[0])
                log_msg("discord: READY carried a qos_token");
            log_msg("discord: gateway ready");
            if(time_spent_send(d) < 0){
                log_msg("discord: time-spent init send failed; continuing");
            }
            /* The "connected" notification is raised by the daemon, which
             * knows whether this was a first connect or a recovery after a
             * failed one. Firing it here meant every successful READY
             * notified -- once per reconnect. */
            return 0;
        }
        /* other pre-READY events: ignore */
    }
    ws_close(&d->ws); d->connected=0;
    return -1;
}

int discord_take_rotated_token(discord_t *d, char *out, size_t cap){
    if(!d || !out || cap == 0 || !d->ws.rotated_token[0]) return 0;
    size_t n = strlen(d->ws.rotated_token);
    if(n >= cap) return -1;
    for(size_t i = 0; i < n; i++){
        unsigned char c = (unsigned char)d->ws.rotated_token[i];
        if(c <= 0x20 || c > 0x7e){
            memset(d->ws.rotated_token, 0, sizeof d->ws.rotated_token);
            return -1;
        }
    }
    memcpy(out, d->ws.rotated_token, n + 1);
    memset(d->ws.rotated_token, 0, sizeof d->ws.rotated_token);
    return 1;
}

int discord_take_rotated_qos(discord_t *d, char *out, size_t cap){
    if(!d || !out || cap == 0 || !d->ws.rotated_qos[0]) return 0;
    size_t n = strlen(d->ws.rotated_qos);
    if(n >= cap) return -1;
    for(size_t i = 0; i < n; i++){
        unsigned char c = (unsigned char)d->ws.rotated_qos[i];
        if(!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
             (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=' ||
             c == '-' || c == '_')){
            memset(d->ws.rotated_qos, 0, sizeof d->ws.rotated_qos);
            return -1;
        }
    }
    memcpy(out, d->ws.rotated_qos, n + 1);
    memset(d->ws.rotated_qos, 0, sizeof d->ws.rotated_qos);
    return 1;
}

void discord_clear_credentials(discord_t *d){
    if(!d) return;
    memset(d->token, 0, sizeof d->token);
    memset(d->qos_token, 0, sizeof d->qos_token);
    memset(d->ws.rotated_token, 0, sizeof d->ws.rotated_token);
    memset(d->ws.rotated_qos, 0, sizeof d->ws.rotated_qos);
    memset(d->ws.env.auth_token, 0, sizeof d->ws.env.auth_token);
    d->ws.env.have_auth_token = 0;
    memset(d->ws.env.qos_token, 0, sizeof d->ws.env.qos_token);
    d->ws.env.have_qos_token = 0;
}

static int presence_window_open(const discord_t *d, int64_t now){
    /* Discord's documented gateway presence limit is 5 updates per 60
     * seconds per connection; matching it keeps bursts (launch flicker,
     * reconcile) from tripping 4008/coalescing on the server side. */
    int recent = 0;
    for(size_t i = 0; i < sizeof d->presence_sent_at / sizeof d->presence_sent_at[0]; i++){
        int64_t sent = d->presence_sent_at[i];
        if(sent > 0 && (now < sent || now - sent < 60)) recent++;
    }
    return recent < 5;
}

static void presence_mark_sent(discord_t *d, int64_t now){
    d->presence_sent_at[d->presence_next] = now;
    d->presence_next = (d->presence_next + 1u) %
        (unsigned)(sizeof d->presence_sent_at / sizeof d->presence_sent_at[0]);
}

static int presence_send(discord_t *d, const char *json, size_t len){
    if(!presence_window_open(d, orbis_mono_s())){
        if(len + 1 > sizeof d->pending_presence) return -1;
        memcpy(d->pending_presence, json, len);
        d->pending_presence[len] = 0;
        d->pending_presence_len = len;
        log_dbg("presence coalesced by gateway rate limit");
        return 1;
    }
    if(ws_send_text(&d->ws, json, len) < 0) return -1;
    presence_mark_sent(d, orbis_mono_s());
    return 0;
}

static int presence_flush(discord_t *d){
    if(!d->pending_presence_len || !presence_window_open(d, orbis_mono_s())) return 0;
    if(ws_send_text(&d->ws, d->pending_presence, d->pending_presence_len) < 0) return -1;
    presence_mark_sent(d, orbis_mono_s());
    memset(d->pending_presence, 0, d->pending_presence_len);
    d->pending_presence_len = 0;
    return 0;
}

static int heartbeat_send(discord_t *d, int64_t now){
    jl_val_t *hb = discord_build_heartbeat(d->seq);
    char *payload = hb ? jl_stringify(hb) : NULL;
    jl_free(hb);
    if(!payload || ws_send_text(&d->ws, payload, strlen(payload)) < 0){
        free(payload);
        return -1;
    }
    free(payload);
    d->last_heartbeat = now;
    if(!d->sent_hb) d->last_ack = now;
    d->sent_hb = 1;
    return 0;
}

/* Lowercase titleId into an asset-key buffer. Returns key length. */
static size_t asset_key(const char *title_id, char *key, size_t cap){
    size_t ki = 0;
    if(!title_id || !key || cap == 0) return 0;
    for(size_t i = 0; title_id[i] && ki < cap-1; i++){
        char c = title_id[i];
        if(c>='A'&&c<='Z') c += 'a'-'A';
        if((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_') key[ki++]=c;
    }
    key[ki] = 0;
    return ki;
}

/* Test seam: pure activity-JSON builder (no sockets). token may be ""
 * to skip the mp: proxy (deterministic offline tests). NULL on OOM. */
jl_val_t *discord_build_activity(const char *state, const char *name,
                          const char *details,
                          const char *asset_idle, const char *asset_playing,
                          const char *title_id, const char *application_id,
                          const char *art_base_url, const char *art_url,
                          const char *small_art_url,
                          int64_t started_epoch, const char *token){
    if(!name) return NULL;
    jl_val_t *act=jl_new_object();
    if(!act) return NULL;
    jl_obj_set(act,"name",jl_new_string(name?name:""));
    {
        /* Media apps (Netflix/YouTube/...) post Watching/Listening;
         * everything else is type 0 (Playing). */
        int atype = (title_id && title_id[0]) ? detect_media_type(title_id) : 0;
        jl_obj_set(act,"type",jl_new_int(atype));
    }
    /* Console platform header: Discord renders "Playing on PlayStation"
     * with the PS icon from this field (same mechanism XeCord uses with
     * "xbox"). */
    jl_obj_set(act,"platform",jl_new_string("ps4"));
    /* Second visible line. Never the raw title ID: that renders as noise
     * under the name, and twice when the name itself fell back to the ID.
     * Callers pass a short human phrase (what you are doing); the
     * firmware version belongs in `state`, alongside the timer. */
    if(details&&details[0]) jl_obj_set(act,"details",jl_new_string(details));
    if(state&&state[0]) jl_obj_set(act,"state",jl_new_string(state));
    if(started_epoch>0){
        /* Seconds since epoch -> milliseconds; an already-millisecond value
         * is accepted as-is. Never emit an empty timestamps object. */
        int64_t start_ms = started_epoch < 100000000000LL ? started_epoch*1000LL
                         : (started_epoch < 100000000000000LL ? started_epoch : 0);
        if(start_ms > 0){
            jl_val_t *ts=jl_new_object();
            if(!ts){ jl_free(act); return NULL; }
            jl_obj_set(ts,"start",jl_new_int(start_ms));
            jl_obj_set(act,"timestamps",ts);
        }
    }
    if(application_id&&application_id[0])
        jl_obj_set(act,"application_id",jl_new_string(application_id));
    else if(title_id&&title_id[0]&&!(art_base_url&&art_base_url[0])&&!(art_url&&art_url[0])){
        /* No artwork will appear without a shared app or art URL pack:
         * say so once instead of failing silently every update. */
        static int art_warned = 0;
        if(!art_warned){ art_warned = 1;
            log_msg("art: no application_id or art_base_url; presence sends without artwork"); }
    }
    /* Artwork (verified on hardware 2026-09-23): raw https URLs and
     * dangling asset keys drop the whole activity. A cover URL is first
     * resolved to an mp: external-asset proxy (Sony CDN or art_base_url
     * pack); if that POST fails the cover is omitted entirely. A bare
     * uploaded asset key is sent as-is. "settings"/"browser" use idle art
     * too, same as home. */
    int idle_art = title_id && title_id[0] &&
                   (!strcmp(title_id,"home") || !strcmp(title_id,"settings") ||
                    !strcmp(title_id,"browser"));
    if(idle_art && application_id && application_id[0]){
        /* Idle tile: PlayStation logo. home_art (arrives as art_url):
         * http(s) URL -> mp: proxy; bare value -> uploaded asset key
         * used as-is; empty -> <art_base_url>home.png when the pack
         * carries it. A URL that fails mp: sends NO assets (never a
         * dangling key: those drop the whole activity). */
        const char *hsrc = (art_url&&art_url[0]) ? art_url : NULL;
        char home_pack[320] = "";
        if(hsrc && strchr(hsrc, '"')) hsrc = NULL; /* config garbage fails
            soft to the pack default, never a broken JSON POST */
        if(hsrc && strncmp(hsrc, "http", 4) != 0){
            for(const char *q = hsrc; *q; q++){
                char ch = *q;
                if(!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_')){
                    hsrc = NULL; /* not a valid asset key: pack default */
                    break;
                }
            }
        }
        if(!hsrc && art_base_url&&art_base_url[0]){
            int n=snprintf(home_pack,sizeof home_pack,"%shome.png",art_base_url);
            if(n>0 && (size_t)n<sizeof home_pack) hsrc = home_pack;
        }
        char hmp[512] = "";
        /* Prefer the configured idle asset key: already uploaded to the
         * Discord app, so it costs no external-assets round trip and
         * works with no network. art_url stays the fallback so an
         * operator who prefers a URL is not overridden. */
        const char *himg = NULL;
        if(asset_idle && asset_idle[0]){
            himg = asset_idle;
        } else {
        if(hsrc && !strncmp(hsrc,"http",4)){
            if(token && token[0] && art_resolve_mp(application_id, token, hsrc, hmp, sizeof hmp))
                himg = hmp;
        } else if(hsrc){
            himg = hsrc; /* operator-supplied uploaded key: trusted */
        }
        }
        if(himg){
            jl_val_t *as=jl_new_object();
            if(as){
                jl_obj_set(as,"large_image",jl_new_string(himg));
                jl_obj_set(as,"large_text",jl_new_string(name?name:""));
                jl_obj_set(act,"assets",as);
            }
        }
    } else if(title_id&&title_id[0]&&application_id&&application_id[0]){
        char mp[512] = "";
        const char *src_url = (art_url&&art_url[0]) ? art_url : NULL;
        char pack_url[320] = "";
        if(!src_url && art_base_url&&art_base_url[0]&&title_id){
            char key[16];
            if(asset_key(title_id, key, sizeof key) >= 4){
                int n=snprintf(pack_url,sizeof pack_url,"%s%s.png",art_base_url,key);
                if(n>0 && (size_t)n<sizeof pack_url) src_url = pack_url;
            }
        }
        if(src_url && strncmp(src_url, "http", 4) != 0 && !strchr(src_url, '"')){
            /* operator-supplied uploaded asset key: trusted, no POST */
            jl_val_t *as=jl_new_object();
            if(as){
                jl_obj_set(as,"large_image",jl_new_string(src_url));
                jl_obj_set(act,"assets",as);
            }
        } else if(src_url && token && token[0] &&
           art_resolve_mp(application_id, token, src_url, mp, sizeof mp)){
            jl_val_t *as=jl_new_object();
            if(as){
                jl_obj_set(as,"large_image",jl_new_string(mp));
                jl_obj_set(act,"assets",as);
            }
        } else if(src_url){
            /* external-assets POST failed (bad token/offline/rate limit):
             * never emit a bare asset key nobody uploaded -- dangling keys
             * drop the whole activity. Omit the cover; the badge (if any)
             * below still gets attached. */
            log_msg("art: no cover for %s (external-assets unresolved)", title_id);
        }
    }
    /* No corner badge / hover tooltip on game presence: the official PSN
     * activity is just cover art, title and timer. The legacy small badge
     * rendered as an overlapping "PlayStation 4" bubble on Discord, so it is
     * intentionally not emitted. */
    (void)asset_playing;
    (void)small_art_url;
    if(g_cfg.join_button){
        /* Gateway op 3 PRESENCE_UPDATE shape (verified against Discord's
         * documented activity object): buttons is an array of LABEL strings,
         * while clickable targets live in metadata.button_urls. Sending
         * {label,url} objects here makes Discord silently drop the whole
         * activity, which is why the presence vanished with the first
         * implementation. */
        jl_val_t *btns = jl_new_array();
        jl_val_t *urls = jl_new_array();
        jl_val_t *meta = jl_new_object();
        if(btns && urls && meta){
            jl_arr_push(btns, jl_new_string("Join orbisRPC"));
            jl_arr_push(urls, jl_new_string("https://discord.gg/BWEyfcT7ZQ"));
            jl_obj_set(meta, "button_urls", urls);
            jl_obj_set(act, "buttons", btns);
            jl_obj_set(act, "metadata", meta);
        } else {
            if(meta) jl_free(meta);
            if(urls) jl_free(urls);
            if(btns) jl_free(btns);
        }
    }
    return act;
}

int discord_set_presence_ex(discord_t *d, const char *state, const char *name,
                          const char *details,
                          const char *asset_idle, const char *asset_playing,
                         const char *title_id, const char *application_id,
                         const char *art_base_url, const char *art_url,
                         const char *small_art_url,
                         int64_t started_epoch){
    if(!d || !d->connected || !name) return -1;
    jl_val_t *act = discord_build_activity(state, name, details,
        asset_idle, asset_playing, title_id,
        application_id, art_base_url, art_url, small_art_url, started_epoch, d->token);
    if(!act) return -1;
    jl_val_t *dd=jl_new_object();
    jl_obj_set(dd,"activities",jl_new_array());
    jl_arr_push(jl_obj_get(dd,"activities"), act);
    jl_obj_set(dd,"status",jl_new_string("online"));
    /* NOT idle: Gateway expects null, not 0. Sending 0 asserts
     * "idle since 1970" and can wedge the client timer at 0:00. */
    jl_obj_set(dd,"since",jl_new_null());
    jl_obj_set(dd,"afk",jl_new_bool(0));
    jl_val_t *root=jl_new_object();
    if(!root){ jl_free(dd); return -1; }
    jl_obj_set(root,"op",jl_new_int(3));
    jl_obj_set(root,"d",dd);
    char *s=jl_stringify(root); jl_free(root);
    if(!s) return -1;
    int r=presence_send(d,s,strlen(s)); free(s);
    return r;
}

int discord_clear_presence(discord_t *d){
    if(!d || !d->connected) return -1;
    jl_val_t *dd=jl_new_object();
    jl_obj_set(dd,"activities",jl_new_array());
    jl_obj_set(dd,"status",jl_new_string("online")); /* stay visible, just idle */
    jl_obj_set(dd,"since",jl_new_null());
    jl_obj_set(dd,"afk",jl_new_bool(0));
    jl_val_t *root=jl_new_object();
    if(!root){ jl_free(dd); return -1; }
    jl_obj_set(root,"op",jl_new_int(3));
    jl_obj_set(root,"d",dd);
    char *s=jl_stringify(root); jl_free(root);
    if(!s) return -1;
    int r=presence_send(d,s,strlen(s)); free(s);
    return r;
}

int discord_tick(discord_t *d){
    if(!d || !d->connected) return -1;
    int64_t now=orbis_mono_s();
    long hb_s=(long)(d->hb_interval_ms/1000); if(hb_s<5)hb_s=5;
    /* gateway must ack heartbeats; 2 missed intervals means it's gone */
    if(d->sent_hb && now-d->last_ack > hb_s*2+15){
        log_msg("heartbeat timeout (no ack)");
        d->connected=0;
        return -1;
    }
    /* fire slightly EARLY (tick cadence adds up to ~1s of jitter) so we are
     * always inside the gateway's heartbeat window */
    long fire = hb_s>3 ? hb_s-2 : hb_s;
    if(now-d->last_heartbeat >= fire){
        if(heartbeat_send(d, now) < 0){
            log_msg("heartbeat send failed; reconnecting");
            d->connected=0;
            return -1;
        }
    }
    if(presence_flush(d) < 0){
        log_msg("queued presence send failed; reconnecting");
        d->connected=0;
        return -1;
    }
    /* drain pending server frames (non-blocking); 2048 covers the dispatch
     * envelope ({"t":..,"s":N,..) with margin — big payloads are consumed
     * inside ws_recv_frame regardless of this cap */
    char buf[2048]; int op=0,fin=0;
    for(int i=0;i<32;i++){
        op=0;
        fin=0;
        int nr=ws_recv_frame(&d->ws,buf,sizeof buf,&op,&fin);
        if(nr==-3){ log_msg("skipped oversized frame"); continue; }
        if(nr<0){ d->connected=0; return -1; }
        if(op==8){ /* WS CLOSE: payload starts with a 2-byte big-endian code */
            if(!fin){ log_msg("fragmented close; reconnecting"); d->connected=0; return -1; }
            if(nr==0){ log_msg("gateway closed without a status code"); d->connected=0; return -1; }
            unsigned code = 0;
            if(!close_status_payload(buf, nr, &code)){
                log_msg("malformed close payload (len %d); reconnecting", nr);
                d->connected=0; return -1;
            }
            log_msg("gateway closed: code=%u",code);
            d->connected=0;
            return discord_close_code_rc(code);
        }
        if(op==9){
            if(ws_pong(&d->ws, (const unsigned char *)buf, (size_t)nr) < 0){
                log_msg("websocket PONG send failed; reconnecting");
                d->connected=0;
                return -1;
            }
            continue;
        }
        if(nr==0) break;
        if(op!=1 && op!=0) continue;
        if(!valid_gateway_json(buf)){
            log_msg("malformed gateway JSON; ignoring frame");
            continue;
        }
        switch(gw_op(buf, (size_t)nr)){
        case 0: /* DISPATCH: only the sequence matters to us */
            gw_seq(d, buf, (size_t)nr);
            break;
        case 7: /* RECONNECT requested */
            log_msg("gateway: reconnect requested");
            d->connected=0;
            return -1;
        case 9: /* INVALID_SESSION: session dead, fresh IDENTIFY needed.
                   * Distinct code so the caller retries promptly instead of
                   * doubling into a long backoff. */
            log_msg("gateway: invalid session");
            d->connected=0;
            return -3;
        case 11:
            d->last_ack=now;
            break;
        case 1:
            if(heartbeat_send(d, now) < 0){
                log_msg("requested heartbeat send failed; reconnecting");
                d->connected=0;
                return -1;
            }
            break;
        default: break;
        }
    }
    return 0;
}
