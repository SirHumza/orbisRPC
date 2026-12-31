/* Standalone gateway regressions. Build from the repo root with:
 * cc -std=c11 -D_DEFAULT_SOURCE -Iorbisrpc tests/test_gateway_safety.c \
 *   orbisrpc/jsonlite.c orbisrpc/b64.c -o /tmp/test_gateway_safety
 * /tmp/test_gateway_safety
 */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../orbisrpc/discord.c"
#include "../orbisrpc/ws_env.c"
#include "../orbisrpc/ws_frag.c"
#include "../orbisrpc/ws_frame.h"
#include "../orbisrpc/ws_frame.c"
#include "../orbisrpc/gwstate.c"

cfg_t g_cfg;
static int64_t fake_now;
static int sent;
static int pongs;
static size_t last_pong_len;
static unsigned char last_pong[125];
static int scripted_recv;
static int scripted_result;
static int scripted_opcode;
static int scripted_fin;
static const char *scripted_payload;
static int connect_script;
static int auth_step;
static int connect_attempts;
static const char *script_hello;
static int auth_heartbeat_script;

int64_t orbis_mono_s(void){ return fake_now; }
void log_msg(const char *fmt, ...){ (void)fmt; }
void log_dbg(const char *fmt, ...){ (void)fmt; }
int art_resolve_mp(const char *app_id, const char *token, const char *url,
                   char *out, size_t cap){
    (void)app_id; (void)token; (void)url; (void)out; (void)cap; return -1;
}
int detect_media_type(const char *title){ (void)title; return 0; }
int ws_connect(ws_t *w, const char *host, int port, const char *resource, const char *key){
    (void)host; (void)port; (void)resource; (void)key;
    connect_attempts++;
    if(connect_script){ w->connected = 1; return 0; }
    return -1;
}
int ws_connect_ex(ws_t *w, const char *host, int port, const char *resource,
                  const char *key, const char *ua, const char *ch,
                  const char *lang, const char *plat){
    (void)ua; (void)ch; (void)lang; (void)plat;
    return ws_connect(w, host, port, resource, key);
}
static char last_sent[8192];
static char last_identify[8192];
int ws_send_text(ws_t *w, const char *msg, size_t len){
    (void)w;
    sent++;
    if(msg && len < sizeof last_sent){
        memcpy(last_sent, msg, len);
        last_sent[len] = 0;
        if(strstr(msg, "\"op\":2") && len < sizeof last_identify){
            memcpy(last_identify, msg, len);
            last_identify[len] = 0;
        }
    }
    return (int)len;
}
int ws_recv_frame(ws_t *w, char *buf, size_t cap, int *op, int *fin){
    if(connect_script == 2){
        /* HELLO, then an early READY envelope while the body drains, then a
         * heartbeat request and a PING during the drain, then completion. */
        static const char *hello = "{\"op\":10,\"d\":{\"heartbeat_interval\":45000}}";
        static const char *ready = "{\"op\":0,\"s\":42,\"t\":\"READY\"}";
        static const char *hb = "{\"op\":1,\"d\":null}";
        int step = auth_step++;
        if(step == 0){
            strcpy(buf, hello);
            if(op) *op = 1;
            if(fin) *fin = 1;
            return (int)strlen(buf);
        }
        if(step == 1){
            strcpy(buf, ready);
            w->env_active = 1;
            w->skip_left = 5;
            if(op) *op = 1;
            if(fin) *fin = 1;
            return (int)strlen(buf);
        }
        if(step == 2){
            strcpy(buf, hb);
            if(op) *op = 1;
            if(fin) *fin = 1;
            return (int)strlen(buf);
        }
        if(step == 3){
            memcpy(buf, "hi", 2);
            if(op) *op = 9;
            if(fin) *fin = 1;
            return 2;
        }
        if(step == 4){
            w->env_active = 0;
            w->skip_left = 0;
            strcpy(w->rotated_token, "rotated-drain");
            strcpy(w->rotated_qos, "ZGVyaXZlZA==");
            return 0;
        }
        return -1;
    }
    if(connect_script){
        static const char *hello = "{\"op\":10,\"d\":{\"heartbeat_interval\":45000}}";
        static const char *heartbeat = "{\"op\":1,\"d\":null}";
        static const char *ready = "{\"op\":0,\"s\":42,\"t\":\"READY\",\"d\":{}}";
        assert(auth_step < (auth_heartbeat_script ? 3 : 2));
        const char *frame = auth_step == 0 ? (script_hello ? script_hello : hello)
            : auth_heartbeat_script && auth_step == 1 ? heartbeat : ready;
        auth_step++;
        size_t n = strlen(frame);
        assert(n <= cap);
        memcpy(buf, frame, n);
        if(n < cap) buf[n] = 0;
        if(op) *op = 1;
        if(fin) *fin = 1;
        return (int)n;
    }
    if(!scripted_recv) return 0;
    scripted_recv = 0;
    if(op) *op = scripted_opcode;
    if(fin) *fin = scripted_fin;
    if(scripted_result > 0 && scripted_payload){
        size_t n = (size_t)scripted_result < cap ? (size_t)scripted_result : cap;
        memcpy(buf, scripted_payload, n);
        if(n < cap) buf[n] = 0;
    }
    return scripted_result;
}
int ws_pong(ws_t *w, const unsigned char *payload, size_t len){
    (void)w;
    assert(len <= sizeof last_pong);
    if(len) memcpy(last_pong, payload, len);
    last_pong_len = len;
    pongs++;
    return 0;
}
int ws_close(ws_t *w){ (void)w; return 0; }

static void test_malformed_numbers(void){
    const char overflow[] = "{\"op\":999999999999999999999999,\"d\":{}}";
    const char suffix[] = "{\"op\":11x,\"d\":{}}";
    const char seq_overflow[] = "{\"op\":0,\"s\":999999999999999999999999,\"t\":\"READY\"}";
    discord_t d;
    memset(&d, 0, sizeof d);
    d.seq = 17;
    assert(gw_op(overflow, sizeof overflow - 1) == -1);
    assert(gw_op(suffix, sizeof suffix - 1) == -1);
    assert(valid_gateway_json(overflow)); /* JSON-valid, but integer range is not */
    gw_seq(&d, seq_overflow, sizeof seq_overflow - 1);
    assert(d.seq == 17);
    assert(!valid_gateway_json("{\"op\":11,"));
}

static void test_identify_shape(void){
    jl_val_t *identify = discord_build_identify("test-token");
    assert(identify);
    const jl_val_t *data = jl_obj_get(identify, "d");
    assert(data && data->type == JL_OBJECT);
    const jl_val_t *token = jl_obj_get(data, "token");
    assert(token && !strcmp(token->str, "test-token"));
    assert(jl_obj_get(data, "qos_token") == NULL);
    const jl_val_t *caps = jl_obj_get(data, "capabilities");
    assert(caps && caps->type == JL_NUMBER && caps->inum == 1767421);
    const jl_val_t *props = jl_obj_get(data, "properties");
    assert(props && props->type == JL_OBJECT);
    const jl_val_t *v = jl_obj_get(props, "browser");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "Chrome"));
    v = jl_obj_get(props, "os");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "Mac OS X"));
    v = jl_obj_get(props, "os_version");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "10.15.7"));
    v = jl_obj_get(props, "system_locale");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "en-GB"));
    v = jl_obj_get(props, "has_client_mods");
    assert(v && v->type == JL_BOOL && v->num == 1);
    v = jl_obj_get(props, "browser_user_agent");
    assert(v && v->type == JL_STRING && strstr(v->str, "Chrome/150.0.0.0"));
    v = jl_obj_get(props, "browser_version");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "150.0.0.0"));
    v = jl_obj_get(props, "client_build_number");
    assert(v && v->type == JL_NUMBER && v->inum == 700817);
    v = jl_obj_get(props, "release_channel");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "stable"));
    v = jl_obj_get(props, "client_app_state");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "focused"));
    v = jl_obj_get(props, "gateway_connect_reasons");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "AppSkeleton"));
    v = jl_obj_get(props, "is_fast_connect");
    assert(v && v->type == JL_BOOL && v->num == 0);
    v = jl_obj_get(props, "installation_id");
    assert(v && v->type == JL_STRING && strlen(v->str) == 36);
    v = jl_obj_get(props, "client_launch_id");
    assert(v && v->type == JL_STRING && strlen(v->str) == 36);
    assert(jl_obj_get(props, "client_version") == NULL);
    assert(jl_obj_get(props, "os_sdk_version") == NULL);
    const jl_val_t *cs = jl_obj_get(data, "client_state");
    assert(cs && cs->type == JL_OBJECT);
    v = jl_obj_get(cs, "guild_versions");
    assert(v && v->type == JL_OBJECT);
    assert(jl_obj_get(cs, "highest_last_message_id") == NULL);
    const jl_val_t *pr = jl_obj_get(data, "presence");
    assert(pr && pr->type == JL_OBJECT);
    v = jl_obj_get(pr, "since");
    assert(v && v->type == JL_NUMBER && v->inum == 0);
    jl_free(identify);

    /* REST super-properties must carry the same web identity as IDENTIFY. */
    jl_val_t *sp = discord_build_super_properties();
    assert(sp && sp->type == JL_OBJECT);
    v = jl_obj_get(sp, "browser");
    assert(v && !strcmp(v->str, "Chrome"));
    v = jl_obj_get(sp, "client_build_number");
    assert(v && v->type == JL_NUMBER && v->inum == 700817);
    v = jl_obj_get(sp, "browser_user_agent");
    assert(v && strstr(v->str, "Chrome/150.0.0.0"));
    assert(jl_obj_get(sp, "installation_id") == NULL);
    jl_free(sp);

    /* _ex emits qos_token only when present and keeps installation_id. */
    const char *inst = "11111111-2222-4333-8444-555555555555";
    identify = discord_build_identify_ex("test-token", "d3FwcGVk", inst);
    assert(identify);
    data = jl_obj_get(identify, "d");
    v = jl_obj_get(data, "qos_token");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "d3FwcGVk"));
    props = jl_obj_get(data, "properties");
    v = jl_obj_get(props, "installation_id");
    assert(v && v->type == JL_STRING && !strcmp(v->str, inst));
    jl_free(identify);
    identify = discord_build_identify_ex("test-token", "", inst);
    assert(identify);
    data = jl_obj_get(identify, "d");
    assert(jl_obj_get(data, "qos_token") == NULL);
    jl_free(identify);
}

static void test_identity_overrides_propagate(void){
    discord_t d;
    connect_script = 1;
    auth_step = 0;
    sent = 0;
    last_identify[0] = 0;
    memset(&g_cfg, 0, sizeof g_cfg);
    strcpy(g_cfg.web_browser, "Edge");
    strcpy(g_cfg.web_os, "Windows");
    strcpy(g_cfg.web_browser_version, "131.0.0.0");
    strcpy(g_cfg.web_os_version, "10.0.0");
    strcpy(g_cfg.web_user_agent, "Mozilla/5.0 TestEdge/131.0.0.0");
    strcpy(g_cfg.web_sec_ch_ua, "\"Microsoft Edge\";v=\"131\"");
    strcpy(g_cfg.web_locale, "en-US");
    strcpy(g_cfg.web_timezone, "America/New_York");
    strcpy(g_cfg.web_accept_language, "en-US,en;q=0.9");
    g_cfg.web_client_build = 700999;
    assert(discord_connect(&d, "test-token", NULL, NULL) == 0);
    jl_val_t *sent_json = jl_parse(last_identify, strlen(last_identify));
    assert(sent_json && sent_json->type == JL_OBJECT);
    const jl_val_t *sd = jl_obj_get(sent_json, "d");
    const jl_val_t *sp = jl_obj_get(sd, "properties");
    const jl_val_t *v = jl_obj_get(sp, "browser");
    assert(v && !strcmp(v->str, "Edge"));
    v = jl_obj_get(sp, "os");
    assert(v && !strcmp(v->str, "Windows"));
    v = jl_obj_get(sp, "browser_user_agent");
    assert(v && !strcmp(v->str, "Mozilla/5.0 TestEdge/131.0.0.0"));
    v = jl_obj_get(sp, "browser_version");
    assert(v && !strcmp(v->str, "131.0.0.0"));
    v = jl_obj_get(sp, "os_version");
    assert(v && !strcmp(v->str, "10.0.0"));
    v = jl_obj_get(sp, "system_locale");
    assert(v && !strcmp(v->str, "en-US"));
    v = jl_obj_get(sp, "client_build_number");
    assert(v && v->type == JL_NUMBER && v->num == 700999.0);
    v = jl_obj_get(sp, "client_heartbeat_session_id");
    assert(v && v->type == JL_STRING && strlen(v->str) == 36);
    discord_web_identity_t id;
    discord_identity_resolve(&id);
    assert(!strcmp(id.sec_ch_platform, "Windows"));
    assert(!strcmp(id.accept_language, "en-US,en;q=0.9"));
    assert(!strcmp(id.timezone, "America/New_York"));
    jl_free(sent_json);
    connect_script = 0;
    memset(&g_cfg, 0, sizeof g_cfg);
    discord_clear_credentials(&d);
}

static void test_qos_token_wrap(void){
    /* DerivedQosData bytes: field1 bytes "hi" (12 02 68 69) + field3 varint */
    const unsigned char derived[] = {0x0a, 0x02, 'h', 'i', 0x18, 0x07};
    char derived_b64[64], wrapped[128], expected[160];
    b64_encode(derived, sizeof derived, derived_b64);
    assert(discord_wrap_qos_token(derived_b64, 1, wrapped,
                                  sizeof wrapped) == 0);
    /* QosToken: field1 {is_active:true} = 0a 02 08 01, field2 = derived */
    unsigned char raw[96];
    size_t w = 0;
    raw[w++] = 0x0a; raw[w++] = 0x02; raw[w++] = 0x08; raw[w++] = 0x01;
    raw[w++] = 0x12; raw[w++] = (unsigned char)sizeof derived;
    memcpy(raw + w, derived, sizeof derived); w += sizeof derived;
    b64_encode(raw, w, expected);
    assert(!strcmp(wrapped, expected));
    /* active=0 flips only the client_provided flag */
    assert(discord_wrap_qos_token(derived_b64, 0, wrapped,
                                  sizeof wrapped) == 0);
    assert(wrapped[4] == 'A' || wrapped[4] == 'B' || wrapped[4] == 'C' ||
           wrapped[4] == 'D'); /* decodes to 0a 02 08 00 ... */
    unsigned char chk[96];
    int n = b64_decode(wrapped, chk, sizeof chk);
    assert(n == (int)w);
    assert(chk[0] == 0x0a && chk[1] == 0x02 && chk[2] == 0x08 &&
           chk[3] == 0x00);
    assert(discord_wrap_qos_token("not base64!", 1, wrapped,
                                  sizeof wrapped) == -1);
    assert(discord_wrap_qos_token(derived_b64, 1, wrapped, 8) == -1);
    assert(discord_wrap_qos_token(NULL, 1, wrapped, sizeof wrapped) == -1);
}

static void test_b64_decode_bounds(void){
    unsigned char out[8];
    assert(b64_decode("", out, sizeof out) == -1);
    assert(b64_decode("AAAA", out, sizeof out) == 3);
    assert(b64_decode("AA==", out, sizeof out) == 1);
    assert(b64_decode("AAA=", out, sizeof out) == 2);
    assert(b64_decode("A===", out, sizeof out) == -1);
    assert(b64_decode("AA=A", out, sizeof out) == -1);
    assert(b64_decode("!!!!", out, sizeof out) == -1);
    assert(b64_decode("AAAA", out, 2) == -1);
    assert(b64_decode("AA==", NULL, sizeof out) == -1);
}

static void test_rotation_take_validation(void){
    discord_t d;
    char out[32] = {0};
    memset(&d, 0, sizeof d);
    strcpy(d.ws.rotated_token, "rotated-B");
    assert(discord_take_rotated_token(&d, out, 4) == -1);
    assert(!strcmp(d.ws.rotated_token, "rotated-B"));
    assert(discord_take_rotated_token(&d, out, sizeof out) == 1);
    assert(!strcmp(out, "rotated-B") && d.ws.rotated_token[0] == 0);
    strcpy(d.ws.rotated_token, "bad token");
    assert(discord_take_rotated_token(&d, out, sizeof out) == -1);
    assert(d.ws.rotated_token[0] == 0);
}

static void test_qos_take_validation(void){
    discord_t d;
    char out[64] = {0};
    memset(&d, 0, sizeof d);
    strcpy(d.ws.rotated_qos, "QUJD");
    assert(discord_take_rotated_qos(&d, out, 4) == -1);
    assert(!strcmp(d.ws.rotated_qos, "QUJD"));
    assert(discord_take_rotated_qos(&d, out, sizeof out) == 1);
    assert(!strcmp(out, "QUJD") && d.ws.rotated_qos[0] == 0);
    strcpy(d.ws.rotated_qos, "bad qos!");
    assert(discord_take_rotated_qos(&d, out, sizeof out) == -1);
    assert(d.ws.rotated_qos[0] == 0);
    strcpy(d.ws.rotated_qos, "QUJD");
    assert(discord_take_rotated_qos(&d, out, 5) == 1);
}

static void test_credentials_clear_after_session(void){
    discord_t d;
    memset(&d, 0, sizeof d);
    strcpy(d.token, "session-token");
    strcpy(d.qos_token, "wrapped-qos");
    strcpy(d.ws.rotated_token, "rotated-token");
    strcpy(d.ws.rotated_qos, "rotated-qos");
    strcpy(d.ws.env.auth_token, "captured-token");
    d.ws.env.have_auth_token = 1;
    strcpy(d.ws.env.qos_token, "captured-qos");
    d.ws.env.have_qos_token = 1;
    discord_clear_credentials(&d);
    assert(!d.token[0]);
    assert(!d.qos_token[0]);
    assert(!d.ws.rotated_token[0]);
    assert(!d.ws.rotated_qos[0]);
    assert(!d.ws.env.auth_token[0]);
    assert(!d.ws.env.have_auth_token);
    assert(!d.ws.env.qos_token[0]);
    assert(!d.ws.env.have_qos_token);
}

static void test_connect_sends_qos_and_installation(void){
    discord_t d;
    const char *inst = "11111111-2222-4333-8444-555555555555";
    const unsigned char derived[] = {0x0a, 0x02, 'h', 'i'};
    char derived_b64[32];
    b64_encode(derived, sizeof derived, derived_b64);
    connect_script = 1;
    auth_step = 0;
    sent = 0;
    last_sent[0] = 0;
    last_identify[0] = 0;
    assert(discord_connect(&d, "test-token", derived_b64, inst) == 0);
    assert(!strcmp(d.installation_id, inst));
    assert(!strcmp(discord_installation_id(), inst));
    assert(d.qos_token[0]);
    jl_val_t *sent_json = jl_parse(last_identify, strlen(last_identify));
    assert(sent_json && sent_json->type == JL_OBJECT);
    const jl_val_t *sd = jl_obj_get(sent_json, "d");
    assert(sd && sd->type == JL_OBJECT);
    const jl_val_t *q = jl_obj_get(sd, "qos_token");
    assert(q && q->type == JL_STRING && !strcmp(q->str, d.qos_token));
    const jl_val_t *sp = jl_obj_get(sd, "properties");
    const jl_val_t *si = jl_obj_get(sp, "installation_id");
    assert(si && si->type == JL_STRING && !strcmp(si->str, inst));
    jl_free(sent_json);
    connect_script = 0;
    discord_clear_credentials(&d);
    /* installation_id is not a secret; it stays available for REST headers */
    assert(!strcmp(discord_installation_id(), inst));
}

static void test_ws_env_captures_qos_token(void){
    ws_env_t env;
    ws_env_init(&env);
    /* qos_token arrives BEFORE auth_token, both at depth 2, with decoys. */
    const char *a = "{\"op\":0,\"t\":\"READY\",\"d\":{"
                    "\"meta\":{\"qos_token\":\"nested-decoy\"},"
                    "\"qos_token\":\"ZGVyaXZlZC0x\",\"pad\":\"";
    const char *b = "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx";
    const char *c = "\",\"auth_token\":\"rotated-Q\"}}";
    ws_env_feed(&env, (const unsigned char *)a, strlen(a));
    ws_env_feed(&env, (const unsigned char *)b, strlen(b));
    assert(env.have_qos_token);
    assert(!env.have_auth_token);
    ws_env_feed(&env, (const unsigned char *)c, strlen(c));
    char out[64] = {0};
    assert(ws_env_take_qos_token(&env, out, 4) == -1);
    assert(env.have_qos_token);
    assert(ws_env_take_qos_token(&env, out, sizeof out) == 1);
    assert(!strcmp(out, "ZGVyaXZlZC0x"));
    assert(ws_env_take_qos_token(&env, out, sizeof out) == 0);
    assert(ws_env_take_auth_token(&env, out, sizeof out) == 1);
    assert(!strcmp(out, "rotated-Q"));
    /* Split key + value across single-byte feeds. */
    ws_env_init(&env);
    const char *full = "{\"op\":0,\"t\":\"READY\",\"d\":{"
                       "\"qos_token\":\"QUJD\",\"auth_token\":\"ROT\"}}";
    for(size_t i = 0; full[i]; i++)
        ws_env_feed(&env, (const unsigned char *)full + i, 1);
    out[0] = 0;
    assert(ws_env_take_qos_token(&env, out, sizeof out) == 1);
    assert(!strcmp(out, "QUJD"));
    assert(ws_env_take_auth_token(&env, out, sizeof out) == 1);
    assert(!strcmp(out, "ROT"));
    /* Non-READY events never expose either value. */
    ws_env_init(&env);
    const char *ev = "{\"op\":0,\"t\":\"MESSAGE_CREATE\",\"d\":{"
                     "\"qos_token\":\"nope\",\"auth_token\":\"nope\"}}";
    ws_env_feed(&env, (const unsigned char *)ev, strlen(ev));
    assert(env.have_qos_token && env.have_auth_token);
    out[0] = 0;
    assert(ws_env_take_qos_token(&env, out, sizeof out) == 0);
    assert(ws_env_take_auth_token(&env, out, sizeof out) == 0);
    assert(out[0] == 0);
}

static void test_gwstate_roundtrip_and_binding(void){
    const char *path = "/tmp/orbisrpc-gwstate-test.json";
    gw_state_t s;
    remove(path);
    gw_state_defaults(&s);
    assert(gw_token_hash("tok-A") != gw_token_hash("tok-B"));
    assert(gw_token_hash("") == gw_token_hash(NULL));
    assert(gw_token_hash("tok-A") == gw_token_hash("tok-A"));
    assert(gw_state_load(path, &s) == -1);
    assert(!s.installation_id[0] && !s.qos_token[0]);
    assert(gw_state_ensure_installation(&s) == 1);
    assert(strlen(s.installation_id) == 36);
    assert(gw_state_ensure_installation(&s) == 0);
    strcpy(s.qos_token, "ZGVyaXZlZC0x");
    s.token_hash = gw_token_hash("tok-A");
    assert(gw_state_save(path, &s) == 0);
    assert(access(path, F_OK) == 0);
    gw_state_t l;
    gw_state_defaults(&l);
    assert(gw_state_load(path, &l) == 0);
    assert(!strcmp(l.installation_id, s.installation_id));
    assert(!strcmp(l.qos_token, s.qos_token));
    assert(l.token_hash == s.token_hash);
    assert(!strcmp(gw_state_qos_for_token(&l, "tok-A"), "ZGVyaXZlZC0x"));
    assert(gw_state_qos_for_token(&l, "tok-B") == NULL);
    assert(gw_state_qos_for_token(&l, "") == NULL);
    /* Old-format file (extra fields ignored, hex hash parsed). */
    FILE *f = fopen(path, "wb");
    assert(f);
    fputs("{\"token_hash\":\"9c2fea92354100b4\",\"rejected_hash\":\"x\","
          "\"identify_count\":1}", f);
    fclose(f);
    assert(gw_state_load(path, &l) == 0);
    assert(l.token_hash == 0x9c2fea92354100b4ULL);
    assert(!l.qos_token[0]);
    /* Invalid JSON leaves defaults in place. */
    f = fopen(path, "wb");
    assert(f);
    fputs("{not json", f);
    fclose(f);
    strcpy(l.installation_id, "keep");
    assert(gw_state_load(path, &l) == -1);
    assert(!l.installation_id[0]);
    remove(path);
}

static void test_first_heartbeat_ack_window(void){
    discord_t d;
    memset(&d, 0, sizeof d);
    d.connected = 1;
    d.hb_interval_ms = 5000;
    d.last_heartbeat = 0;
    d.last_ack = 0; /* connection/HELLO time, long before the first send */
    fake_now = 100;
    sent = 0;
    assert(discord_tick(&d) == 0);
    assert(sent == 1 && d.sent_hb && d.last_ack == fake_now);

    /* An unacknowledged first heartbeat remains alive until its own timeout. */
    fake_now += 25;
    assert(discord_tick(&d) == 0);
    fake_now++;
    assert(discord_tick(&d) == -1);
}

static void test_connect_resets_session_state_before_identify(void){
    discord_t d;
    memset(&d, 0, sizeof d);
    d.seq = 99;
    d.sent_hb = 1;
    d.presence_next = 4;
    d.presence_sent_at[0] = 456;
    d.pending_presence_len = 3;
    memcpy(d.pending_presence, "old", 3);
    connect_script = 1;
    auth_step = 0;
    assert(discord_connect(&d, "test-token", NULL, NULL) == 0);
    assert(d.connected && d.seq == 42);
    assert(!d.sent_hb && d.presence_next == 0);
    assert(d.presence_sent_at[0] == 0 && d.pending_presence_len == 0);
    connect_script = 0;
    discord_clear_credentials(&d);
}

static void test_auth_heartbeat_request_is_answered_before_ready(void){
    discord_t d;
    connect_script = 1;
    auth_step = 0;
    auth_heartbeat_script = 1;
    sent = 0;
    assert(discord_connect(&d, "test-token", NULL, NULL) == 0);
    assert(sent == 3); /* IDENTIFY, requested heartbeat, time-spent */
    assert(d.sent_hb && d.last_heartbeat == fake_now);
    auth_heartbeat_script = 0;
    connect_script = 0;
    discord_clear_credentials(&d);
}

static void test_ready_drain_answers_control_frames_and_completes(void){
    discord_t d;
    connect_script = 2;
    auth_step = 0;
    sent = 0;
    pongs = 0;
    assert(discord_connect(&d, "test-token", NULL, NULL) == 0);
    assert(sent == 3);   /* IDENTIFY + heartbeat during drain + time-spent */
    assert(pongs == 1);  /* PING during drain answered */
    assert(!strcmp(d.ws.rotated_token, "rotated-drain"));
    assert(!strcmp(d.ws.rotated_qos, "ZGVyaXZlZA=="));
    assert(d.connected && d.seq == 42);
    char tok[64], qos[64];
    assert(discord_take_rotated_token(&d, tok, sizeof tok) == 1);
    assert(!strcmp(tok, "rotated-drain"));
    assert(discord_take_rotated_qos(&d, qos, sizeof qos) == 1);
    assert(!strcmp(qos, "ZGVyaXZlZA=="));
    connect_script = 0;
    discord_clear_credentials(&d);
}

static void test_connect_rejects_credentials_that_do_not_fit(void){
    discord_t d;
    char long_token[513];
    memset(long_token, 'x', sizeof long_token - 1);
    long_token[sizeof long_token - 1] = 0;
    connect_attempts = 0;
    assert(discord_connect(&d, long_token, NULL, NULL) == -1);
    assert(!d.token[0] && connect_attempts == 0);
}

static void test_unrelated_dispatch_does_not_ack_heartbeat(void){
    static const char dispatch[] = "{\"op\":0,\"s\":7,\"t\":\"PRESENCE_UPDATE\"}";
    discord_t d;
    memset(&d, 0, sizeof d);
    d.connected = 1;
    d.hb_interval_ms = 5000;
    d.last_heartbeat = fake_now;
    d.last_ack = fake_now;
    d.sent_hb = 1;
    scripted_recv = 1;
    scripted_result = (int)sizeof dispatch - 1;
    scripted_opcode = 1;
    scripted_fin = 1;
    scripted_payload = dispatch;
    assert(discord_tick(&d) == 0);
    assert(d.last_ack == fake_now);

    fake_now += 26; /* > 2 heartbeat intervals + 15 second grace */
    d.last_heartbeat = fake_now;
    assert(discord_tick(&d) == -1);
    assert(!d.connected);
}

static void test_server_heartbeat_request_is_answered_immediately(void){
    static const char request[] = "{\"op\":1,\"d\":null}";
    discord_t d;
    memset(&d, 0, sizeof d);
    d.connected = 1;
    d.hb_interval_ms = 45000;
    d.last_heartbeat = fake_now;
    d.last_ack = fake_now;
    d.sent_hb = 1;
    scripted_recv = 1;
    scripted_result = (int)sizeof request - 1;
    scripted_opcode = 1;
    scripted_fin = 1;
    scripted_payload = request;
    sent = 0;
    assert(discord_tick(&d) == 0);
    assert(sent == 1);
    assert(d.last_heartbeat == fake_now);
}

static void test_out_of_range_hello_heartbeat_interval_uses_default(void){
    static const char hello[] =
        "{\"op\":10,\"d\":{\"heartbeat_interval\":1e300}}";
    discord_t d;
    connect_script = 1;
    auth_step = 0;
    script_hello = hello;
    assert(discord_connect(&d, "test-token", NULL, NULL) == 0);
    assert(d.hb_interval_ms == 45000);
    script_hello = NULL;
    connect_script = 0;
    discord_clear_credentials(&d);
}

static int tick_close_code(unsigned code){
    unsigned char payload[2] = {
        (unsigned char)(code >> 8), (unsigned char)(code & 0xff)
    };
    discord_t d;
    memset(&d, 0, sizeof d);
    d.connected = 1;
    d.hb_interval_ms = 5000;
    d.last_heartbeat = fake_now;
    d.last_ack = fake_now;
    d.sent_hb = 1;
    scripted_recv = 1;
    scripted_result = 2;
    scripted_opcode = 8;
    scripted_fin = 1;
    scripted_payload = (const char *)payload;
    int rc = discord_tick(&d);
    assert(!d.connected);
    return rc;
}

static void test_close_code_classification(void){
    assert(discord_close_code_rc(4004) == -2);
    assert(discord_close_code_rc(4008) == -4);
    for(unsigned c = 4010; c <= 4014; c++)
        assert(discord_close_code_rc(c) == -5);
    const unsigned transient[] = {1000, 4000, 4001, 4002, 4003, 4005, 4007, 4009};
    for(size_t i = 0; i < sizeof transient / sizeof transient[0]; i++)
        assert(discord_close_code_rc(transient[i]) == -1);

    assert(tick_close_code(4004) == -2);
    assert(tick_close_code(4008) == -4);
    assert(tick_close_code(4013) == -5);
    assert(tick_close_code(4014) == -5);
    assert(tick_close_code(4001) == -1);
    assert(tick_close_code(4003) == -1);
    assert(tick_close_code(4005) == -1);
}

static void test_empty_close_frame_disconnects_immediately(void){
    discord_t d;
    memset(&d, 0, sizeof d);
    d.connected = 1;
    d.hb_interval_ms = 5000;
    d.last_heartbeat = fake_now;
    d.last_ack = fake_now;
    d.sent_hb = 1;
    scripted_recv = 1;
    scripted_result = 0;
    scripted_opcode = 8;
    scripted_fin = 1;
    scripted_payload = NULL;
    assert(discord_tick(&d) == -1);
    assert(!d.connected);
}

static void test_invalid_close_payload_disconnects(void){
    static const char reserved_code[] = { 0x03, (char)0xED };
    discord_t d;
    memset(&d, 0, sizeof d);
    d.connected = 1;
    d.hb_interval_ms = 5000;
    d.last_heartbeat = fake_now;
    d.last_ack = fake_now;
    d.sent_hb = 1;
    scripted_recv = 1;
    scripted_result = (int)sizeof reserved_code;
    scripted_opcode = 8;
    scripted_fin = 1;
    scripted_payload = reserved_code;
    assert(discord_tick(&d) == -1);
    assert(!d.connected);
}

static void test_empty_ping_is_answered(void){
    discord_t d;
    memset(&d, 0, sizeof d);
    d.connected = 1;
    d.hb_interval_ms = 5000;
    d.last_heartbeat = fake_now;
    d.last_ack = fake_now;
    d.sent_hb = 1;
    scripted_recv = 1;
    scripted_result = 0;
    scripted_opcode = 9;
    scripted_fin = 1;
    scripted_payload = NULL;
    pongs = 0;
    assert(discord_tick(&d) == 0);
    assert(!scripted_recv);
    assert(pongs == 1);
    assert(d.connected);
}

static void test_ping_payload_reaches_pong(void){
    discord_t d;
    memset(&d, 0, sizeof d);
    d.connected = 1;
    d.hb_interval_ms = 5000;
    d.last_heartbeat = fake_now;
    d.last_ack = fake_now;
    d.sent_hb = 1;
    scripted_recv = 1;
    scripted_result = 5;
    scripted_opcode = 9;
    scripted_fin = 1;
    scripted_payload = "probe";
    pongs = 0;
    last_pong_len = 0;
    assert(discord_tick(&d) == 0);
    assert(pongs == 1 && last_pong_len == 5);
    assert(!memcmp(last_pong, "probe", 5));
}

static void test_fragment_reassembly(void){
    ws_frag_t s = {0};
    const unsigned char *message = NULL;
    size_t message_len = 0;
    assert(ws_frag_feed(&s, 0, 1, (const unsigned char *)"x", 1,
                        &message, &message_len) == -1);
    assert(ws_frag_feed(&s, 1, 0, (const unsigned char *)"{\"op\":", 6,
                        &message, &message_len) == 0);
    assert(ws_frag_feed(&s, 0, 0, (const unsigned char *)"0,", 2,
                        &message, &message_len) == 0);
    assert(ws_frag_feed(&s, 0, 1, (const unsigned char *)"\"t\":\"READY\"}", 12,
                        &message, &message_len) == 1);
    assert(message_len == 20);
    assert(!memcmp(message, "{\"op\":0,\"t\":\"READY\"}", 20));
    ws_frag_reset(&s);

    size_t too_big = WS_BODY_MAX + 1;
    unsigned char *large = malloc(too_big);
    assert(large);
    memset(large, 'x', too_big);
    assert(ws_frag_feed(&s, 1, 0, large, too_big, &message, &message_len) == 0);
    assert(s.discarding && s.active && !s.data);
    assert(ws_frag_feed(&s, 0, 1, (const unsigned char *)"tail", 4,
                        &message, &message_len) == -2);
    assert(!s.active && !s.discarding);
    free(large);

    assert(ws_frag_feed(&s, 1, 0, (const unsigned char *)"part", 4,
                        &message, &message_len) == 0);
    assert(ws_frag_feed(&s, 1, 1, (const unsigned char *)"new", 3,
                        &message, &message_len) == -1);
    ws_frag_reset(&s);
}

static void test_websocket_frame_headers(void){
    const unsigned char text[] = {0x81, 0x00};
    const unsigned char reserved_control[] = {0x8b, 0x00};
    const unsigned char reserved_control2[] = {0x8c, 0x00};
    const unsigned char reserved_control3[] = {0x8f, 0x00};
    const unsigned char reserved_data[] = {0x83, 0x00};
    const unsigned char fragmented_ping[] = {0x09, 0x00};
    const unsigned char oversized_ping[] = {0x89, 0x7e};
    const unsigned char reserved_bits[] = {0xc1, 0x00};
    const unsigned char masked_server_frame[] = {0x81, 0x80};
    const unsigned char overflowing_length[] = {
        0x81, 0x7f, 0x80, 0, 0, 0, 0, 0, 0, 0
    };
    assert(ws_frame_header_valid(text, 0));
    assert(!ws_frame_header_valid(reserved_control, 0));
    assert(!ws_frame_header_valid(reserved_control2, 0));
    assert(!ws_frame_header_valid(reserved_control3, 0));
    assert(!ws_frame_header_valid(reserved_data, 0));
    assert(!ws_frame_header_valid(fragmented_ping, 0));
    assert(!ws_frame_header_valid(oversized_ping, 126));
    assert(!ws_frame_header_valid(reserved_bits, 0));
    assert(!ws_frame_header_valid(masked_server_frame, 0));
    assert(!ws_frame_header_valid(overflowing_length, UINT64_MAX));
}

static void test_masked_control_frame_echo_encoding(void){
    const unsigned char payload[] = "probe";
    const unsigned char mask[] = {0x12, 0x34, 0x56, 0x78};
    unsigned char frame[131];
    size_t n = ws_control_frame_encode(0x0a, payload, sizeof payload - 1,
                                       mask, frame, sizeof frame);
    assert(n == 11 && frame[0] == 0x8a && frame[1] == 0x85);
    assert(!memcmp(frame + 2, mask, sizeof mask));
    for(size_t i = 0; i < sizeof payload - 1; ++i)
        assert((unsigned char)(frame[6 + i] ^ mask[i % 4]) == payload[i]);
    assert(ws_control_frame_encode(0x0a, payload, 126, mask,
                                   frame, sizeof frame) == 0);
    assert(ws_control_frame_encode(0x0b, payload, sizeof payload - 1, mask,
                                   frame, sizeof frame) == 0);
}

static void test_close_payload_validation(void){
    const unsigned char valid[] = { 0x03, 0xE8, 'o', 'k' };
    const unsigned char rotated[] = { 0x0F, 0xA4 };
    const unsigned char one_byte[] = { 0x03 };
    const unsigned char zero_code[] = { 0x00, 0x00 };
    const unsigned char reserved[] = { 0x03, 0xED };
    const unsigned char invalid_utf8[] = { 0x03, 0xE8, 0xC0, 0xAF };
    unsigned code = 123;
    assert(ws_close_payload_valid(NULL, 0, &code) && code == 0);
    assert(ws_close_payload_valid(valid, sizeof valid, &code) && code == 1000);
    assert(ws_close_payload_valid(rotated, sizeof rotated, &code) && code == 4004);
    assert(!ws_close_payload_valid(one_byte, sizeof one_byte, &code));
    assert(!ws_close_payload_valid(zero_code, sizeof zero_code, &code));
    assert(!ws_close_payload_valid(reserved, sizeof reserved, &code));
    assert(!ws_close_payload_valid(invalid_utf8, sizeof invalid_utf8, &code));
    unsigned char oversized[126] = { 0x03, 0xE8 };
    assert(!ws_close_payload_valid(oversized, sizeof oversized, &code));
}

static void test_bounded_large_envelope(void){
    char payload[4096];
    strcpy(payload, "{\"op\":0,\"s\":41,\"t\":\"READY\",\"d\":\"");
    size_t used = strlen(payload);
    memset(payload + used, 'x', 3000);
    used += 3000;
    strcpy(payload + used, "\"}");

    ws_env_t env;
    ws_env_init(&env);
    ws_env_feed(&env, (const unsigned char *)payload, strlen(payload));
    assert(ws_env_is_ready(&env));
    char envelope[128];
    size_t n = ws_env_render(&env, envelope, sizeof envelope);
    assert(n && !strcmp(envelope, "{\"op\":0,\"s\":41,\"t\":\"READY\"}"));
}

static void test_token_fields_require_ready_envelope(void){
    ws_env_t env;
    ws_env_init(&env);
    const char *not_ready = "{\"op\":0,\"t\":\"MESSAGE_CREATE\",\"d\":{"
                            "\"auth_token\":\"should-not-rotate\"}}";
    ws_env_feed(&env, (const unsigned char *)not_ready, strlen(not_ready));
    assert(env.have_auth_token);
    assert(!ws_env_is_ready(&env));
    char out[64] = {0};
    assert(ws_env_take_auth_token(&env, out, sizeof out) == 0);
    assert(out[0] == 0);

    ws_env_init(&env);
    const char *ready = "{\"op\":0,\"t\":\"READY\",\"d\":{"
                        "\"meta\":{\"auth_token\":\"nested-decoy\"},"
                        "\"auth_token\":\"rotated-A\"}}";
    ws_env_feed(&env, (const unsigned char *)ready, strlen(ready));
    assert(ws_env_take_auth_token(&env, out, 4) == -1); /* retain on short buffer */
    assert(env.have_auth_token);
    assert(ws_env_take_auth_token(&env, out, sizeof out) == 1);
    assert(!strcmp(out, "rotated-A"));
    assert(ws_env_take_auth_token(&env, out, sizeof out) == 0);
}

static void test_split_ready_rotation_with_decoys(void){
    ws_env_t env;
    ws_env_init(&env);
    const char *a = "{\"op\":0,\"t\":\"READY\",\"d\":{\"note\":\"auth_token decoy\",";
    const char *b = "\"auth_token\":\"rotated-";
    const char *c = "C\"}}";
    ws_env_feed(&env, (const unsigned char *)a, strlen(a));
    ws_env_feed(&env, (const unsigned char *)b, strlen(b));
    assert(!env.have_auth_token); /* incomplete value is not promoted */
    ws_env_feed(&env, (const unsigned char *)c, strlen(c));
    char out[64] = {0};
    assert(ws_env_take_auth_token(&env, out, sizeof out) == 1);
    assert(!strcmp(out, "rotated-C"));
}

int main(void){
    test_malformed_numbers();
    test_identify_shape();
    test_qos_token_wrap();
    test_b64_decode_bounds();
    test_rotation_take_validation();
    test_qos_take_validation();
    test_credentials_clear_after_session();
    test_connect_sends_qos_and_installation();
    test_identity_overrides_propagate();
    test_ws_env_captures_qos_token();
    test_gwstate_roundtrip_and_binding();
    test_first_heartbeat_ack_window();
    test_connect_resets_session_state_before_identify();
    test_auth_heartbeat_request_is_answered_before_ready();
    test_ready_drain_answers_control_frames_and_completes();
    test_connect_rejects_credentials_that_do_not_fit();
    test_unrelated_dispatch_does_not_ack_heartbeat();
    test_server_heartbeat_request_is_answered_immediately();
    test_out_of_range_hello_heartbeat_interval_uses_default();
    test_close_code_classification();
    test_empty_close_frame_disconnects_immediately();
    test_invalid_close_payload_disconnects();
    test_empty_ping_is_answered();
    test_ping_payload_reaches_pong();
    test_fragment_reassembly();
    test_websocket_frame_headers();
    test_masked_control_frame_echo_encoding();
    test_close_payload_validation();
    test_bounded_large_envelope();
    test_token_fields_require_ready_envelope();
    test_split_ready_rotation_with_decoys();
    return 0;
}
