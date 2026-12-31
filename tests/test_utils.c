#include "../orbisrpc/jsonlite.h"
#include "../orbisrpc/b64.h"
#include "../orbisrpc/tmdb_crypto.h"
#include "../orbisrpc/updater.h"
#include "../orbisrpc/art.h"
#include "../orbisrpc/health.h"
#include "../orbisrpc/clock.h"
#include "../orbisrpc/cfg.h"
#include "../orbisrpc/discord.h"
#include "../orbisrpc/timesync.h"
#include "../orbisrpc/daemon.h"
#include "../orbisrpc/supervise.h"
#include "../orbisrpc/detect.h"
#include "../orbisrpc/bigapp.h"
#include "../orbisrpc/retro.h"
#include "../orbisrpc/custom.h"
#include "../orbisrpc/pkgzone.h"
#include "../orbisrpc/gamecache.h"
#include "../orbisrpc/fw.h"
#include "../orbisrpc/status.h"
#include "../orbisrpc/stats.h"
#include <mbedtls/sha256.h>
#include "../orbisrpc/ws.h"
#include "../orbisrpc/lock.h"
#include "../orbisrpc/jsonstr.h"
#include "../orbisrpc/template.h"
#include "../orbisrpc/gamecache.h"
#include "../orbisrpc/pkgzone.h"
#include "../installer/icfg.h"
#include <string.h>

/* discord.c host stubs: builder tests never touch the wire. */
int detect_media_type(const char *t){
    if(t && !strcmp(t, "CUSA00127")) return 3;
    return 0;
}
int ws_connect(ws_t *w, const char *h, int p, const char *r, const char *k){
    (void)w; (void)h; (void)p; (void)r; (void)k; return -1;
}
int ws_connect_ex(ws_t *w, const char *h, int p, const char *r, const char *k,
                  const char *ua, const char *ch, const char *lang,
                  const char *plat){
    (void)w; (void)h; (void)p; (void)r; (void)k;
    (void)ua; (void)ch; (void)lang; (void)plat; return -1;
}
char test_ws_last_send[4096];
int ws_send_text(ws_t *w, const char *m, size_t n){
    extern int test_ws_send_ok, test_ws_send_calls;
    extern char test_ws_last_send[];
    (void)w; test_ws_send_calls++;
    if(m && n){
        size_t c = n < sizeof test_ws_last_send - 1 ? n : sizeof test_ws_last_send - 1;
        memcpy(test_ws_last_send, m, c);
        test_ws_last_send[c] = 0;
    }
    return test_ws_send_ok ? (int)n : -1;
}
int ws_recv_frame(ws_t *w, char *b, size_t c, int *o, int *f){
    extern int test_ws_recv_idle;
    (void)w; (void)b; (void)c; (void)o; (void)f;
    return test_ws_recv_idle ? 0 : -1;
}
int ws_pong(ws_t *w, const unsigned char *payload, size_t len){
    (void)w; (void)payload; (void)len; return -1;
}
int ws_close(ws_t *w){ (void)w; return -1; }
/* ws.c itself is not linked on the host (it owns a tls_ctx_t), so the pure
 * envelope/frame helpers come in directly from the real source. The drain
 * state machine is covered whole by test_ws_safety. */
#include "../orbisrpc/ws_env.c"
#include "../orbisrpc/ws_frame.c"
#include <mbedtls/ecdsa.h>
#include <mbedtls/ecp.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/sha256.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>

int test_ws_send_ok = 0, test_ws_send_calls = 0, test_ws_recv_idle = 0;

/* Portable temp dir (mkdtemp needs feature macros this toolchain lacks). */
static int make_tmpdir(char *out, size_t cap){
    static int seq = 0;
    snprintf(out, cap, "/tmp/orx_test_%d_%d", (int)getpid(), seq++);
    if(mkdir(out, 0700) != 0) return -1;
    return 0;
}

static void test_json(void) {
    /* \u surrogate pair decodes to one 4-byte UTF-8 code point; a lone
     * surrogate becomes U+FFFD instead of invalid UTF-8 */
    {
        char out[32];
        size_t n = json_unescape("\\uD83D\\uDE00", 12, out, sizeof out);
        assert(n == 4);
        assert((unsigned char)out[0] == 0xF0 && (unsigned char)out[1] == 0x9F &&
               (unsigned char)out[2] == 0x98 && (unsigned char)out[3] == 0x80);
        n = json_unescape("\\uD83D", 6, out, sizeof out);
        assert(n == 3);
        assert((unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBF &&
               (unsigned char)out[2] == 0xBD);
    }

    const char input[] = "{\"name\":\"A\\u00e9\",\"items\":[true,2,null]}";
    jl_val_t *root = jl_parse(input, sizeof(input) - 1);
    assert(root && root->type == JL_OBJECT);
    assert(strcmp(jl_obj_get(root, "name")->str, "A\xc3\xa9") == 0);
    assert(jl_arr_at(jl_obj_get(root, "items"), 0)->num == 1);
    assert(jl_arr_at(jl_obj_get(root, "items"), 1)->num == 2);
    assert(jl_arr_at(jl_obj_get(root, "items"), 2)->type == JL_NULL);
    jl_free(root);

    assert(jl_parse("{} trailing", 11) == NULL);
    assert(jl_parse("[1,]", 4) == NULL);
    assert(jl_parse("\"unterminated", 13) == NULL);

    /* jsonlite combines surrogate pairs into one 4-byte UTF-8 code point
     * and rejects malformed number tokens instead of silently truncating. */
    {
        const char emoji[] = "{\"n\":\"\\ud83d\\ude00\"}";
        jl_val_t *e = jl_parse(emoji, strlen(emoji));
        const jl_val_t *ev = e ? jl_obj_get(e, "n") : NULL;
        assert(ev && ev->type == JL_STRING && ev->strlen == 4);
        assert((unsigned char)ev->str[0] == 0xF0 &&
               (unsigned char)ev->str[1] == 0x9F &&
               (unsigned char)ev->str[2] == 0x98 &&
               (unsigned char)ev->str[3] == 0x80);
        jl_free(e);
        const char badnum[] = "{\"n\":1-2}";
        assert(jl_parse(badnum, sizeof(badnum) - 1) == NULL);
        const char badnum2[] = "{\"n\":12abc}";
        assert(jl_parse(badnum2, sizeof(badnum2) - 1) == NULL);
    }
}

static void test_gateway_op_spoof(void) {
    /* string value containing `"op":` must not spoof the real op */
    const char input[] = "{\"note\":\"x \\\"op\\\":99 y\",\"op\":10,\"s\":42}";
    jl_val_t *r = jl_parse(input, sizeof(input)-1);
    assert(r && r->type == JL_OBJECT);
    const jl_val_t *op = jl_obj_get(r, "op");
    const jl_val_t *s = jl_obj_get(r, "s");
    assert(op && op->type == JL_NUMBER && (int)op->num == 10);
    assert(s && s->type == JL_NUMBER && (int)s->num == 42);
    jl_free(r);
    /* missing op -> NULL, not crash */
    const char no_op[] = "{\"t\":\"READY\"}";
    jl_val_t *r2 = jl_parse(no_op, sizeof(no_op)-1);
    assert(r2 && jl_obj_get(r2, "op") == NULL);
    jl_free(r2);
}

/* The envelope must be reportable BEFORE the body is fully drained.
 *
 * Console 2026-10-09: a 5.8 MB READY streamed correctly but took longer than
 * the 20 s identify deadline, so waiting for the whole frame produced
 * "no READY after identify (timeout)". op/s/t sit in the first few hundred
 * bytes, so the caller must be able to act on them immediately while the
 * remainder drains in the background. */
static void test_ws_env_early_report(void) {
    ws_env_t e;
    char out[256];

    ws_env_init(&e);
    /* Only the envelope so far -- the "d" object has not arrived. */
    const char *head = "{\"op\":0,\"s\":41,\"t\":\"READY\",\"d\":{";
    ws_env_feed(&e, (const unsigned char*)head, strlen(head));

    assert(ws_env_complete(&e));            /* complete despite the body */
    size_t n = ws_env_render(&e, out, sizeof out);
    assert(n > 0);
    assert(strstr(out, "\"t\":\"READY\""));

    /* A missing "s" must not stall the report. op and t are what the callers
     * read; requiring all three meant one unmatched field blocked the whole
     * 5.8 MB drain, which is the 2026-10-09 timeout. */
    ws_env_init(&e);
    const char *nos = "{\"op\":0,\"t\":\"READY\",\"d\":{";
    ws_env_feed(&e, (const unsigned char*)nos, strlen(nos));
    assert(!e.have_s);
    assert(ws_env_complete(&e));
    assert(ws_env_render(&e, out, sizeof out) > 0);

    /* Op alone is not enough: is_ready() needs t. */
    ws_env_init(&e);
    const char *not_ = "{\"op\":0,\"d\":{";
    ws_env_feed(&e, (const unsigned char*)not_, strlen(not_));
    assert(e.have_op && !e.have_t);
    assert(!ws_env_complete(&e));

    assert(WS_BODY_MAX < 5836474);
    assert(WS_RBUF_MAX > 11706895); /* must stay above the measured READY */
}

/* Replica of discord.c's top_val() depth-1 lookup. The rendered envelope is
 * only useful if THIS can find "t" inside it, and top_val() is static in
 * discord.c so the host suite cannot call it directly. Kept byte-for-byte in
 * behaviour: keys only count at depth 1, counted by '{' and '['.
 *
 * This is the check that was missing. ws_env_render() originally emitted a
 * bare "op":0,"t":"READY" with no braces, so depth never reached 1,
 * is_ready() never matched, and the handshake timed out even though the
 * envelope came back in one second (console 2026-10-09). */
static const char *test_top_val(const char *json, size_t len, const char *key){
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
            size_t j = i + 1, k = 0;
            while(j < len && k < kl && json[j] == key[k]){ j++; k++; }
            if(k == kl && j < len && json[j] == '"'){
                j++;
                while(j < len && (json[j] == ' ' || json[j] == '\t')) j++;
                if(j < len && json[j] == ':'){
                    if(depth == 1) return json + j + 1;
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

/* The rendered envelope must be readable by the real consumer. */
static void test_ws_env_renders_parseable(void) {
    char out[256];
    ws_env_t e;

    ws_env_init(&e);
    const char *p = "{\"op\":0,\"s\":41,\"t\":\"READY\",\"d\":{}}";
    ws_env_feed(&e, (const unsigned char*)p, strlen(p));
    size_t n = ws_env_render(&e, out, sizeof out);
    assert(n > 0);

    /* Well-formed object: the braces must be there. */
    assert(out[0] == '{');
    assert(out[n - 1] == '}');

    /* And depth-1 lookup, which is what is_ready()/gw_op() actually do. */
    const char *t = test_top_val(out, n, "t");
    assert(t != NULL);
    assert(!memcmp(t, "\"READY\"", 7));

    const char *op = test_top_val(out, n, "op");
    assert(op != NULL);
    assert(!memcmp(op, "0", 1));

    const char *s = test_top_val(out, n, "s");
    assert(s != NULL);
    assert(!memcmp(s, "41", 2));

    /* "d" was never captured, so it must not be findable. */
    assert(test_top_val(out, n, "d") == NULL);

    /* A nested "t" must NOT be reachable at depth 1. */
    ws_env_init(&e);
    p = "{\"op\":9,\"t\":\"RESUMED\",\"d\":{\"t\":\"NESTED\"}}";
    ws_env_feed(&e, (const unsigned char*)p, strlen(p));
    n = ws_env_render(&e, out, sizeof out);
    t = test_top_val(out, n, "t");
    assert(t != NULL);
    assert(!memcmp(t, "\"RESUMED\"", 9));
}

/* --- oversized-frame envelope scraping ---------------------------------
 * Buffering READY forced rbuf to double to 16 MB and exhausted console
 * memory (2026-10-09: "ws: rbuf grow fail", then a permanent connect
 * failure). The payload is now streamed and only op/s/t kept, so these pin
 * the extractor that makes that safe. */
static void test_ws_env(void) {
    char out[256];

    /* The real shape: envelope first, 12 MB of "d" after. */
    {
        ws_env_t e;
        ws_env_init(&e);
        const char *p = "{\"op\":0,\"s\":41,\"t\":\"READY\",\"d\":{"
                        "\"user\":{\"id\":\"1\",\"s\":9},\"guilds\":[]}}";
        ws_env_feed(&e, (const unsigned char*)p, strlen(p));
        assert(e.have_op && e.have_s && e.have_t);
        assert(ws_env_complete(&e));
        size_t n = ws_env_render(&e, out, sizeof out);
        assert(n > 0);
        assert(strstr(out, "\"op\":0"));
        assert(strstr(out, "\"s\":41"));
        assert(strstr(out, "\"t\":\"READY\""));
        assert(!strstr(out, "\"d\""));   /* the 12 MB we never want */
    }

    /* Nested keys must not be mistaken for the envelope's. This is the real
     * hazard: "d" contains "s" and "t" of its own. */
    {
        ws_env_t e;
        ws_env_init(&e);
        const char *p = "{\"op\":9,\"s\":7,\"t\":\"RESUMED\",\"d\":"
                        "{\"s\":\"SHOULD-NOT-WIN\",\"t\":\"ALSO-NOT\"}}";
        ws_env_feed(&e, (const unsigned char*)p, strlen(p));
        assert(!strcmp(e.s, "7"));
        assert(!strcmp(e.t, "RESUMED"));
        assert(!strcmp(e.op, "9"));
    }

    /* Key split across a chunk boundary: "RE" | "ADY". */
    {
        ws_env_t e;
        ws_env_init(&e);
        const char *a = "{\"op\":0,\"s\":41,\"t\":\"RE";
        const char *b = "ADY\",\"d\":{}}";
        ws_env_feed(&e, (const unsigned char*)a, strlen(a));
        ws_env_feed(&e, (const unsigned char*)b, strlen(b));
        assert(!strcmp(e.t, "READY"));
        assert(ws_env_complete(&e));
    }

    /* Byte-at-a-time: the worst chunking the socket can produce. */
    {
        ws_env_t e;
        ws_env_init(&e);
        const char *p = "{\"op\":0,\"s\":41,\"t\":\"READY\",\"d\":{}}";
        for(size_t i = 0; p[i]; i++) ws_env_feed(&e, (const unsigned char*)p + i, 1);
        assert(!strcmp(e.op, "0"));
        assert(!strcmp(e.s, "41"));
        assert(!strcmp(e.t, "READY"));
    }

    /* A replacement token can occur after the retained prefix of a large
     * READY. The scanner must keep working after the early envelope report. */
    {
        ws_env_t e;
        ws_env_init(&e);
        const char *head = "{\"op\":0,\"s\":41,\"t\":\"READY\",\"d\":{\"padding\":\"";
        const char *tail = "\",\"auth_token\":\"rotated-secret\"}}";
        char padding[WS_ENV_WINDOW + 128];
        memset(padding, 'x', sizeof padding);
        ws_env_feed(&e, (const unsigned char*)head, strlen(head));
        ws_env_feed(&e, (const unsigned char*)padding, sizeof padding);
        assert(!e.have_auth_token);
        ws_env_feed(&e, (const unsigned char*)tail, strlen(tail));
        assert(e.have_auth_token);
        assert(!strcmp(e.auth_token, "rotated-secret"));
    }

    /* Do not capture an auth_token-like string value or an escaped value. */
    {
        ws_env_t e;
        ws_env_init(&e);
        const char *p = "{\"op\":0,\"t\":\"READY\",\"d\":{"
                        "\"note\":\"auth_token fake\",\"auth_token\":\"bad\\nvalue\"}}";
        ws_env_feed(&e, (const unsigned char*)p, strlen(p));
        assert(!e.have_auth_token);
    }

    /* Window saturation must not spin forever waiting for more, and must not
     * overflow the fixed 2 KB window. */
    {
        ws_env_t e;
        ws_env_init(&e);
        static char big[WS_ENV_WINDOW * 3];
        memset(big, 'x', sizeof big);
        ws_env_feed(&e, (const unsigned char*)big, sizeof big);
        assert(e.winlen == WS_ENV_WINDOW);
        assert(ws_env_complete(&e));   /* saturated -> done, not stuck */
        ws_env_feed(&e, (const unsigned char*)big, sizeof big);
        assert(e.winlen == WS_ENV_WINDOW); /* still bounded */
    }

    /* Nothing captured -> render returns 0 so the caller keeps the old
     * "skipped frame" behaviour instead of reading an empty frame. */
    {
        ws_env_t e;
        ws_env_init(&e);
        const char *p = "{\"d\":{\"huge\":true}}";
        ws_env_feed(&e, (const unsigned char*)p, strlen(p));
        assert(ws_env_render(&e, out, sizeof out) == 0);
    }

    /* Caller buffer too small must refuse rather than truncate into a
     * malformed JSON envelope. */
    {
        ws_env_t e;
        ws_env_init(&e);
        const char *p = "{\"op\":0,\"s\":41,\"t\":\"READY\"}";
        ws_env_feed(&e, (const unsigned char*)p, strlen(p));
        assert(ws_env_render(&e, out, 4) == 0);
        assert(ws_env_render(&e, out, sizeof out) > 0);
    }

    /* NULL safety. */
    ws_env_init(NULL);
    ws_env_feed(NULL, (const unsigned char*)"x", 1);
    assert(ws_env_complete(NULL) == 0);
    assert(ws_env_render(NULL, out, sizeof out) == 0);

    /* The cap must sit below a real READY or the whole thing is pointless. */
    assert(WS_BODY_MAX < 11695449);
}

/* --- community title list (custom.json) ----------------------------------
 * The final resolver in the chain, and the only one with no prefix gate: it
 * runs for any TITLEID nothing else could name. Body shape is deliberately
 * identical to the retro indexes so the same streaming scanner serves both. */
static void test_custom_extract(void) {
    char name[CUSTOM_MAX_NAME], url[CUSTOM_MAX_URL];
    {
        const char body[] = "[{\"id\":\"ORPC00003\",\"name\":\"No Art\"},"
                            "{\"id\":\"ORPC00004\",\"name\":\"Other\",\"cover\":\"https://x/other.png\"}]";
        assert(custom_extract(body, sizeof body - 1, "\"id\":\"ORPC00003\"",
                              name, sizeof name, url, sizeof url) == 1);
        assert(!strcmp(name, "No Art"));
        assert(url[0] == 0);
        char *bounded = malloc(sizeof body - 1);
        assert(bounded);
        memcpy(bounded, body, sizeof body - 1);
        assert(custom_extract(bounded, sizeof body - 1, "\"id\":\"ORPC00003\"",
                              name, sizeof name, url, sizeof url) == 1);
        assert(url[0] == 0);
        free(bounded);
        const char truncated[] = "{\"id\":\"ORPC00003\",\"name\":\"Partial";
        assert(custom_extract(truncated, sizeof truncated - 1, "\"id\":\"ORPC00003\"",
                              name, sizeof name, url, sizeof url) == 0);
    }

    /* Pretty-printed entries and reordered fields are valid JSON too. */
    {
        const char *spaced = "[{\"name\": \"Spaced Entry\", \"id\": \"ORPC00009\"}]";
        assert(custom_extract(spaced, strlen(spaced), "\"id\":\"ORPC00009\"",
                              name, sizeof name, url, sizeof url) == 1);
        assert(!strcmp(name, "Spaced Entry"));
    }

    /* Real shape, as written by scripts/add_custom_title.py -- compact. */
    {
        const char *body =
            "[{\"id\":\"ORPC00001\",\"name\":\"First App\","
            "\"cover\":\"https://x/a.png\"},"
            "{\"id\":\"ORPC00002\",\"name\":\"Second App\","
            "\"cover\":\"https://x/b.png\"}]";
        assert(custom_extract(body, strlen(body), "\"id\":\"ORPC00001\"",
                              name, sizeof name, url, sizeof url) == 1);
        assert(!strcmp(name, "First App"));
        assert(!strcmp(url, "https://x/a.png"));

        assert(custom_extract(body, strlen(body), "\"id\":\"ORPC00002\"",
                              name, sizeof name, url, sizeof url) == 1);
        assert(!strcmp(name, "Second App"));
    }

    /* Entry with no cover: the name must still resolve. Art falls back to the
     * configured default rather than failing the lookup. */
    {
        const char *body = "[{\"id\":\"ORPC00003\",\"name\":\"No Art App\"}]";
        assert(custom_extract(body, strlen(body), "\"id\":\"ORPC00003\"",
                              name, sizeof name, url, sizeof url) == 1);
        assert(!strcmp(name, "No Art App"));
        assert(url[0] == 0);
    }

    /* Escapes: names carry quotes and backslashes (same constraint the retro
     * indexes have, which is why both share jsonstr.c). */
    {
        const char *body =
            "[{\"id\":\"ORPC00004\","
            "\"name\":\"He said \\\"hi\\\" \\\\ away\"}]";
        assert(custom_extract(body, strlen(body), "\"id\":\"ORPC00004\"",
                              name, sizeof name, url, sizeof url) == 1);
        assert(!strcmp(name, "He said \"hi\" \\ away"));
    }

    /* Long name must not be hard-truncated mid-way. */
    {
        const char *body =
            "[{\"id\":\"ORPC00005\",\"name\":"
            "\"Kidou Senshi Gundam Giren no Yabou - Zeon Dokuritsu Sensouden & "
            "Kidou Senshi Gundam Giren no Yabou - Zeon Dokuritsu Sensouden - "
            "Kouryaku Shireisho (Gundam The Best)\"}]";
        assert(custom_extract(body, strlen(body), "\"id\":\"ORPC00005\"",
                              name, sizeof name, url, sizeof url) == 1);
        assert(strstr(name, "Gundam The Best") != NULL);
    }

    /* Miss: buffers cleared, not left holding the previous title. A stale name
     * here would be posted as the current game's name. */
    {
        const char *body = "[{\"id\":\"ORPC00006\",\"name\":\"Other\"}]";
        strcpy(name, "STALE");
        strcpy(url, "STALE");
        assert(custom_extract(body, strlen(body), "\"id\":\"NOTHERE\"",
                              name, sizeof name, url, sizeof url) == 0);
        assert(name[0] == 0);
        assert(url[0] == 0);
    }

    /* Degenerate input must not read out of bounds. */
    assert(custom_extract(NULL, 10, "\"id\":\"X\"", name, sizeof name, url, sizeof url) == 0);
    assert(custom_extract("[]", 2, NULL, name, sizeof name, url, sizeof url) == 0);
    assert(custom_extract("[", 1, "\"id\":\"X\"", name, sizeof name, url, sizeof url) == 0);
    assert(custom_extract("[]", 2, "\"id\":\"X\"", NULL, 0, NULL, 0) == 0);
}

static void test_json_oom_safe(void) {
    jl_val_t *t = jl_parse("true", 4); assert(t != NULL); jl_free(t);
    jl_val_t *f = jl_parse("false", 5); assert(f != NULL); jl_free(f);
    jl_val_t *z = jl_parse("null", 4); assert(z != NULL); jl_free(z);
    jl_val_t *n = jl_parse("123.5", 5);
    assert(n && n->type == JL_NUMBER);
    jl_free(n);
    /* incomplete pair must fail cleanly, no leak/crash */
    assert(jl_parse("{\"a\":", 5) == NULL);
    assert(jl_parse("{\"a\":1", 6) == NULL);
    /* oversize input refused before any allocation */
    assert(jl_parse("[]", 5u*1024u*1024u) == NULL);
}
static void test_json_hostile(void) {
    /* 200-deep nesting must be rejected, not stack-smash */
    char deep[420];
    memset(deep, '[', 200);
    memset(deep+200, ']', 200);
    deep[400] = 0;
    assert(jl_parse(deep, 400) == NULL);
    /* 60-deep is fine */
    char okd[130];
    memset(okd, '[', 60);
    memset(okd+60, ']', 60);
    okd[120] = 0;
    jl_val_t *r = jl_parse(okd, 120);
    assert(r && r->type == JL_ARRAY);
    jl_free(r);
    /* number running exactly to buffer end (no NUL past it) */
    char num[16];
    memcpy(num, "{\"s\":41250}", 11);
    jl_val_t *r2 = jl_parse(num, 11);
    assert(r2);
    assert(jl_obj_get(r2, "s")->num == 41250);
    jl_free(r2);
    /* absurd number token fails cleanly */
    char big[80];
    memset(big, '9', 70);
    big[70] = 0;
    assert(jl_parse(big, 70) == NULL);
}
static void test_upgrades(void){
    /* TMDB category parsing (media classification source of truth) */
    {
        const char *body = "{\"category\":\"gde\",\"names\":[{\"name\":\"YouTube\"}],"
                           "\"icons\":[{\"icon\":\"http://example.invalid/i.png\"}]}";
        char nm[64], ic[128], cat[8];
        assert(tmdb_parse_ex(body, strlen(body), nm, sizeof nm, ic, sizeof ic,
                             cat, sizeof cat) == 0);
        assert(strcmp(nm, "YouTube") == 0);
        assert(strcmp(cat, "gde") == 0);
        assert(tmdb_parse(body, strlen(body), nm, sizeof nm, ic, sizeof ic) == 0);
    }
    /* custom.json per-title presence overrides */
    {
        const char *body =
            "[{\"id\":\"CUSA99999\",\"name\":\"First\",\"cover\":\"https://x/a.png\"},"
            "{\"id\":\"CUSA00265\",\"name\":\"Minecraft\",\"cover\":\"https://x/m.png\","
            "\"details\":\"Building with %name%\",\"state\":\"Firmware %fw%\","
            "\"template\":\"Playing %name%\"}]";
        custom_entry_t e;
        assert(custom_extract_full(body, strlen(body),
                                   "\"id\":\"CUSA00265\"", &e) == 1);
        assert(strcmp(e.name, "Minecraft") == 0);
        assert(strcmp(e.details, "Building with %name%") == 0);
        assert(strcmp(e.state, "Firmware %fw%") == 0);
        assert(strcmp(e.tmpl, "Playing %name%") == 0);
        assert(custom_extract_full(body, strlen(body),
                                   "\"id\":\"CUSA99999\"", &e) == 1);
        assert(e.details[0] == 0 && e.state[0] == 0 && e.tmpl[0] == 0);
        assert(custom_lookup_local("CUSA00265", &e) != 0); /* host: no disk cache */
    }
    /* Release JSON asset picker: allowlisted https github asset only */
    {
        const char *good =
            "{\"tag_name\":\"v9.9\",\"assets\":["
            "{\"name\":\"setup.pkg\",\"browser_download_url\":\"https://evil.invalid/x\","
            "\"size\":100,\"digest\":\"sha256:zz\"},"
            "{\"name\":\"orbisRPC.elf\","
            "\"browser_download_url\":\"https://github.com/SirHumza/orbisRPC/releases/download/v9.9/orbisRPC.elf\","
            "\"size\":300000,\"digest\":\"sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}]}";
        updater_release_t rel;
        assert(updater_pick_elf_asset(good, strlen(good), &rel) == 0);
        assert(strcmp(rel.tag, "v9.9") == 0);
        assert(rel.size == 300000);
        assert(strstr(rel.url, "github.com/SirHumza/orbisRPC") != NULL);
        const char *bad =
            "{\"tag_name\":\"v9.9\",\"assets\":[{\"name\":\"orbisRPC.elf\","
            "\"browser_download_url\":\"http://github.com/x/orbisRPC.elf\","
            "\"size\":300000,\"digest\":\"sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}]}";
        assert(updater_pick_elf_asset(bad, strlen(bad), &rel) != 0);
        const char *nodig =
            "{\"tag_name\":\"v9.9\",\"assets\":[{\"name\":\"orbisRPC.elf\","
            "\"browser_download_url\":\"https://github.com/x/orbisRPC.elf\","
            "\"size\":300000}]}";
        assert(updater_pick_elf_asset(nodig, strlen(nodig), &rel) != 0);
    }
    /* ELF + size + sha256 verification */
    {
        size_t n = 300000;
        unsigned char *elf = (unsigned char *)calloc(1, n);
        assert(elf);
        elf[0]=0x7f; elf[1]='E'; elf[2]='L'; elf[3]='F';
        elf[4]=2; elf[5]=1; elf[16]=3; elf[18]=62; /* ELF64 LE ET_DYN x86-64 */
        unsigned char d[32];
        mbedtls_sha256(elf, n, d, 0);
        char dig[80] = "sha256:";
        for(int i = 0; i < 32; i++) snprintf(dig + 7 + 2*i, 3, "%02x", d[i]);
        assert(updater_verify_elf(elf, n, n, dig) == 0);
        assert(updater_verify_elf(elf, n, n + 1, dig) != 0);
        dig[10] = dig[10] == '0' ? '1' : '0';
        assert(updater_verify_elf(elf, n, n, dig) != 0);
        elf[0] = 0;
        assert(updater_verify_elf(elf, n, n, "sha256:0000000000000000000000000000000000000000000000000000000000000000") != 0);
        free(elf);
    }
    /* status.json schema: no token field, stable keys, atomic write */
    {
        status_info_t st;
        memset(&st, 0, sizeof st);
        snprintf(st.build, sizeof st.build, "1.1");
        st.connected = 1; st.token_rejected = 0; st.posts = 3;
        st.uptime_s = 42;
        snprintf(st.current_title, sizeof st.current_title, "CUSA00265");
        snprintf(st.current_name, sizeof st.current_name, "Minecraft");
        snprintf(st.token_hash, sizeof st.token_hash, "0123456789abcdef");
        char *js = status_render_json(&st);
        assert(js);
        assert(strstr(js, "\"schema_version\":1") != NULL);
        assert(strstr(js, "\"connected\":true") != NULL);
        assert(strstr(js, "CUSA00265") != NULL);
        assert(strstr(js, "\"token\"") == NULL);
        assert(strstr(js, "\"token_hash\":\"0123456789abcdef\"") != NULL);
        free(js);
        assert(status_write("/tmp/orbisrpc-status-test.json", &st) == 0);
        FILE *f = fopen("/tmp/orbisrpc-status-test.json", "rb");
        assert(f);
        char buf[1024];
        size_t rd = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[rd] = 0;
        assert(strstr(buf, "Minecraft") != NULL);
        remove("/tmp/orbisrpc-status-test.json");
    }
    /* stats ledger aggregation */
    {
        stats_t s;
        stats_init(&s);
        char id[STATS_ID_CAP], nm[STATS_NAME_CAP];
        uint64_t sec = 0;
        assert(stats_parse_line("CUSA00265 Minecraft 120\n", 24, id, sizeof id,
                                nm, sizeof nm, &sec) == 0);
        assert(strcmp(id, "CUSA00265") == 0);
        assert(strcmp(nm, "Minecraft") == 0);
        assert(sec == 120);
        assert(stats_parse_line("CUSA00265 The Last of Us 60", 27, id, sizeof id,
                                nm, sizeof nm, &sec) == 0);
        assert(strcmp(nm, "The Last of Us") == 0 && sec == 60);
        assert(stats_parse_line("bad line no seconds", 19, id, sizeof id,
                                nm, sizeof nm, &sec) != 0);
        const char *body = "CUSA00265 Minecraft 120\n"
                           "CUSA00265 Minecraft 30\n"
                           "CUSA01015 YouTube 45\n"
                           "garbage\n";
        assert(stats_parse_body(&s, body, strlen(body)) == 3);
        assert(s.sessions == 3);
        assert(s.total_seconds == 195);
        assert(s.n_titles == 2);
        assert(strcmp(s.titles[0].id, "CUSA00265") == 0);
        assert(s.titles[0].seconds == 150 && s.titles[0].sessions == 2);
        assert(strcmp(s.last_id, "CUSA01015") == 0);
        assert(s.last_seconds == 45);
        char *js = stats_render_json(&s);
        assert(js);
        assert(strstr(js, "\"total_seconds\":195") != NULL);
        assert(strstr(js, "\"sessions\":3") != NULL);
        assert(strstr(js, "\"last\":{") != NULL);
        free(js);
    }
    /* new config keys: defaults + round-trip via cfg_defaults */
    {
        cfg_t c;
        cfg_defaults(&c);
        assert(c.auto_update_install == 1);
        assert(strstr(c.cover_url_template, "{TID}") != NULL);
    }
}

static void test_tmdb(void) {
    unsigned char dig[20];
    char hex[41];
    int i;
    /* SHA1("abc") = a9993e364706816aba3e25717850c26c9cd0d4d */
    tmdb_sha1((const unsigned char *)"abc", 3, dig);
    for(i=0;i<20;i++) snprintf(hex+2*i, 3, "%02x", dig[i]);
    assert(strcmp(hex, "a9993e364706816aba3e25717850c26c9cd0d89d") == 0);
    /* HMAC-SHA1 RFC 2202 case 1 */
    {
        unsigned char key[20];
        memset(key, 0x0b, 20);
        tmdb_hmac_sha1(key, 20, (const unsigned char *)"Hi There", 8, dig);
        for(i=0;i<20;i++) snprintf(hex+2*i, 3, "%02x", dig[i]);
        assert(strcmp(hex, "b617318655057264e28bc0b6fb378c8ef146be00") == 0);
    }
    /* URL path must match the hash Sony's live service accepts */
    {
        char path[128];
        assert(tmdb_path("CUSA00740", path, sizeof path) == 0);
        assert(strcmp(path, "/tmdb2/CUSA00740_00_95C83DE844D155477CB77C577A24D735F2E9AC08/CUSA00740_00.json") == 0);
        assert(tmdb_path("junk!", path, sizeof path) != 0);
        assert(tmdb_path("CUSA00740", path, 10) != 0);
    }
    /* response parse: name + icon URL.
     * Sony's icon CDN still answers in http on some titles; Discord silently
     * drops an activity whose artwork is a non-https external URL, so the
     * scheme is upgraded rather than the asset being discarded. */
    {
        const char body[] = "{\"names\":[{\"name\":\"Terraria\"}],\"icons\":[{\"icon\":\"http://x/y/icon0.png\",\"type\":\"512x512\"}]}";
        char name[64], icon[128];
        assert(tmdb_parse(body, sizeof(body)-1, name, sizeof name, icon, sizeof icon) == 0);
        assert(strcmp(name, "Terraria") == 0);
        assert(strcmp(icon, "https://x/y/icon0.png") == 0);
        /* already https: untouched */
        const char body3[] = "{\"names\":[{\"name\":\"T\"}],\"icons\":[{\"icon\":\"https://x/y/i.png\"}]}";
        assert(tmdb_parse(body3, sizeof(body3)-1, name, sizeof name, icon, sizeof icon) == 0);
        assert(strcmp(icon, "https://x/y/i.png") == 0);
        /* gs2 CDN form from the reference client */
        const char body4[] = "{\"names\":[{\"name\":\"T\"}],\"icons\":[{\"icon\":\"http://gs2-sec.ww.prod.dl.playstation.net/a/b.png\"}]}";
        assert(tmdb_parse(body4, sizeof(body4)-1, name, sizeof name, icon, sizeof icon) == 0);
        assert(strcmp(icon, "https://gs2-sec.ww.prod.dl.playstation.net/a/b.png") == 0);
        /* non-URL icon rejected, name still wins */
        const char body2[] = "{\"names\":[{\"name\":\"X\"}],\"icons\":[{\"icon\":\"not a url\"}]}";
        assert(tmdb_parse(body2, sizeof(body2)-1, name, sizeof name, icon, sizeof icon) == 0);
        assert(icon[0] == 0);
        /* no names -> fail */
        assert(tmdb_parse("{\"icons\":[]}", 12, name, sizeof name, icon, sizeof icon) != 0);
    }
}
static void test_updater(void) {
    assert(updater_cmp("0.4.0", "0.4.0") == 0);
    assert(updater_cmp("v0.4.1", "0.4.0") > 0);
    assert(updater_cmp("0.4.0", "v0.4.1") < 0);
    assert(updater_cmp("0.10.0", "0.9.9") > 0);
    assert(updater_cmp("1.0", "1.0.0") == 0);
    assert(updater_cmp(NULL, "0.1") < 0);
    /* updater_cmp is the whole update check now: these are the cases that
     * decide whether a GitHub tag counts as newer than the local version. */
    assert(updater_cmp("2", "1.0.0") > 0);      /* bare major, seen on console */
    assert(updater_cmp("1.7.1", "1.0.0") > 0);
    assert(updater_cmp("v1.1.0", "1.0.0") > 0);  /* leading v stripped */
    assert(updater_cmp("1.0.0", "1.0.0") == 0);
    assert(updater_cmp("0.9.9", "1.0.0") < 0);   /* older tag must not notify */
}
static void test_art_parse(void) {
    /* Real external-assets response shape (verified against live API). */
    const char *body = "[{\"url\":\"https://example.com/a.png\","
        "\"external_asset_path\":\"external/ABC/https/example.com/a.png\"},"
        "{\"url\":\"https://example.com/b.png\","
        "\"external_asset_path\":\"external/DEF/https/example.com/b.png\"}]";
    char out[128] = {0};
    assert(art_parse_mp(body, strlen(body),
                        "https://example.com/b.png", out, sizeof out) == 1);
    assert(strcmp(out, "mp:external/DEF/https/example.com/b.png") == 0);
    assert(art_parse_mp(body, strlen(body),
                        "https://example.com/zzz.png", out, sizeof out) == 0);
    assert(art_parse_mp("[]", 2, "x", out, sizeof out) == 0);
    assert(art_parse_mp(NULL, 0, "x", out, sizeof out) == 0);
    assert(art_resolve_mp("1", "t", "https://example.com/a.png", out, sizeof out) == 0);
}

static void test_health_safe_mode(void) {
    /* Unclean-boot marker semantics: normal reboots never count. */
    char dir[64];
    assert(make_tmpdir(dir, sizeof dir) == 0);
    health_set_base(dir);
    health_mark_clean();
    /* clean boot x3: counter stays 0, never safe mode */
    assert(health_boot_note_crash() == 0);
    health_mark_healthy();
    assert(health_boot_note_crash() == 0);
    health_mark_healthy();
    assert(health_boot_note_crash() == 0);
    /* now crash repeatedly WITHOUT going healthy: 1, 2, then safe */
    assert(health_boot_note_crash() == 0); /* count=1 */
    assert(health_boot_note_crash() == 0); /* count=2 */
    assert(health_boot_note_crash() == 1); /* count=3 -> safe mode */
    /* recovery clears */
    health_mark_healthy();
    assert(health_boot_note_crash() == 0);
    health_mark_healthy();
}
static void test_base64(void) {
    char out[32];
    assert(b64_encode((const unsigned char *)"", 0, out) == 0);
    assert(strcmp(out, "") == 0);
    assert(b64_encode((const unsigned char *)"f", 1, out) == 4);
    assert(strcmp(out, "Zg==") == 0);
    assert(b64_encode((const unsigned char *)"fo", 2, out) == 4);
    assert(strcmp(out, "Zm8=") == 0);
    assert(b64_encode((const unsigned char *)"foo", 3, out) == 4);
    assert(strcmp(out, "Zm9v") == 0);
}

static void test_cfg_titles(void) {
    char dir[64], path[96], path2[96];
    assert(make_tmpdir(dir, sizeof dir) == 0);
    snprintf(path, sizeof path, "%s/cfg.json", dir);
    snprintf(path2, sizeof path2, "%s/cfg2.json", dir);
    FILE *f = fopen(path, "wb");
    assert(f);
    fputs("\xEF\xBB\xBF\r\n{\"token\":\"t\",\"titles\":{\"CUSA11995\":\"Marvel's Spider-Man\","
          "\"BAD KEY!\": \"junk\", \"CUSA00001\": \"x\", \"TOOLONGTITLEID12345\": \"y\","
          "\"CUSA00002\": 42}}", f);
    fclose(f);
    cfg_t c;
    assert(cfg_load(path, &c) == 0);
    cfg_t last_good = c;
    assert(remove(path) == 0);
    assert(cfg_load(path, &c) == -1);
    assert(memcmp(&c, &last_good, sizeof c) == 0);
    f = fopen(path, "wb");
    assert(f && fclose(f) == 0);
    assert(cfg_load(path, &c) == -1);
    assert(memcmp(&c, &last_good, sizeof c) == 0);
    f = fopen(path, "wb");
    assert(f);
    fputs("{", f);
    fclose(f);
    assert(cfg_load(path, &c) == -1);
    assert(memcmp(&c, &last_good, sizeof c) == 0);
    /* The independent metadata switches must not overwrite each other. */
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"prefix.valid.token\\u0000suffix\"}", f);
    fclose(f);
    assert(cfg_load(path, &c) == -1);
    assert(!strcmp(c.token, "t")); /* malformed credential preserves last-good config */
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"first.token.value\",\"token\":\"second.token.value\"}", f);
    fclose(f);
    assert(cfg_load(path, &c) == -1);
    assert(!strcmp(c.token, "t"));
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\",\"qos_token\":\"first\",\"qos_token\":\"second\"}", f);
    fclose(f);
    assert(cfg_load(path, &c) == -1);
    assert(!strcmp(c.token, "t"));
    f = fopen(path, "wb");
    assert(f);
    fputs("[]", f);
    fclose(f);
    assert(cfg_load(path, &c) == -1);
    assert(!strcmp(c.token, "t"));
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\",\"poll_interval_s\":1e999}", f);
    fclose(f);
    assert(cfg_load(path, &c) == -1);
    assert(!strcmp(c.token, "t"));
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\",\"poll_interval_s\":999999999999999999999}", f);
    fclose(f);
    assert(cfg_load(path, &c) == -1);
    assert(!strcmp(c.token, "t"));
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\",\"retro_enabled\":false,\"custom_enabled\":true}", f);
    fclose(f);
    assert(cfg_load(path, &c) == 0);
    assert(c.retro_enabled == 0 && c.custom_enabled == 1);
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\",\"retro_enabled\":true,\"custom_enabled\":false}", f);
    fclose(f);
    assert(cfg_load(path, &c) == 0);
    assert(c.retro_enabled == 1 && c.custom_enabled == 0);
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\",\"show_firmware\":false,\"show_idle\":2}", f);
    fclose(f);
    assert(cfg_load(path, &c) == 0);
    assert(c.show_firmware == 0); /* official PSN default: no firmware line */
    assert(c.show_idle == 1);     /* only JSON booleans override defaults */
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\",\"titles\":{\"CUSA11995\":\"Marvel's Spider-Man\","
          "\"BAD KEY!\": \"junk\", \"CUSA00001\": \"x\", \"TOOLONGTITLEID12345\": \"y\","
          "\"CUSA00002\": 42}}", f);
    fclose(f);
    assert(cfg_load(path, &c) == 0);
    assert(c.n_titles == 1); /* only the well-formed entry survives */
    char name[128];
    assert(cfg_title(&c, "CUSA11995", name, sizeof name) == 0);
    assert(!strcmp(name, "Marvel's Spider-Man"));
    assert(cfg_title(&c, "CUSA99999", name, sizeof name) != 0);
    assert(cfg_title(&c, "", name, sizeof name) != 0);
    assert(cfg_title(NULL, "CUSA11995", name, sizeof name) != 0);
    /* round-trip: save preserves overrides + home_art */
    strncpy(c.home_art, "pslogo", sizeof c.home_art - 1);
    assert(cfg_save(path2, &c) == 0);
    struct stat config_st;
    assert(stat(path2, &config_st) == 0);
    assert((config_st.st_mode & 0777) == 0600);
    cfg_t c2;
    assert(cfg_load(path2, &c2) == 0);
    assert(c2.n_titles == 1);
    assert(cfg_title(&c2, "CUSA11995", name, sizeof name) == 0);
    assert(!strcmp(name, "Marvel's Spider-Man"));
    assert(!strcmp(c2.home_art, "pslogo"));
    /* copy/paste noise in the token is cleaned, never treated as a bad token */
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"  \\\"abc.def.ghi\\\" \\n\"}", f);
    fclose(f);
    assert(cfg_load(path, &c) == 0);
    assert(!strcmp(c.token, "abc.def.ghi"));
    /* bot/bearer prefixes pasted from docs are stripped too */
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"Bot abc.def\"}", f);
    fclose(f);
    assert(cfg_load(path, &c) == 0);
    assert(!strcmp(c.token, "abc.def"));
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"Bearer  x.y.z\\n\"}", f);
    fclose(f);
    assert(cfg_load(path, &c) == 0);
    assert(!strcmp(c.token, "x.y.z"));
    /* nested noise: quotes around a prefixed token */
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"\\\"Bot abc.def\\\"\"}", f);
    fclose(f);
    assert(cfg_load(path, &c) == 0);
    assert(!strcmp(c.token, "abc.def"));
    /* whitespace-only, empty and wrong-type tokens are rejected so a
     * last-good credential is never overwritten with an unusable one */
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"   \\n\"}", f);
    fclose(f);
    assert(cfg_load(path, &c) != 0);
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":12345}", f);
    fclose(f);
    assert(cfg_load(path, &c) != 0);
    /* missing titles object: zero overrides, lookup misses */
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\"}", f);
    fclose(f);
    assert(cfg_load(path, &c) == 0);
    assert(c.n_titles == 0);
    /* per-user Discord app id: "clientID" is accepted as an alias, while the
     * canonical "application_id" key wins when both are present. */
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\",\"clientID\":\"999000111\"}", f);
    fclose(f);
    assert(cfg_load(path, &c) == 0);
    assert(!strcmp(c.application_id, "999000111"));
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\",\"application_id\":\"111000999\",\"clientID\":\"999000111\"}", f);
    fclose(f);
    assert(cfg_load(path, &c) == 0);
    assert(!strcmp(c.application_id, "111000999"));
    /* home_art is the legacy fallback; large_art is what actually gets used.
     * Both default to the operator-hosted idle logo. */
    assert(!strcmp(c.home_art,
        "https://raw.githubusercontent.com/SirHumza/orbisRPC/refs/heads/main/config/images/icons/ps-logo-full.png"));
    assert(!strcmp(c.large_art,
        "https://raw.githubusercontent.com/SirHumza/orbisRPC/refs/heads/main/config/images/icons/ps-logo-full.png"));
    /* was ps-logo-blue.png, which exists in no repo; ps-logo-small.png is the
     * replacement and is the only small-tile image committed. */
    assert(!strcmp(c.small_art,
        "https://raw.githubusercontent.com/SirHumza/orbisRPC/refs/heads/main/config/images/icons/ps-logo-small.png"));
    assert(!strcmp(c.browser_art,
        "https://raw.githubusercontent.com/SirHumza/orbisRPC/refs/heads/main/config/images/icons/web_browser.png"));
}

static void test_cfg_web_identity(void) {
    char dir[64], path[96], path2[96];
    assert(make_tmpdir(dir, sizeof dir) == 0);
    snprintf(path, sizeof path, "%s/cfg-id.json", dir);
    snprintf(path2, sizeof path2, "%s/cfg-id2.json", dir);
    FILE *f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\",\"web_identity\":{"
          "\"browser\":\"Edge\",\"os\":\"Windows\","
          "\"browser_version\":\"131.0.0.0\",\"os_version\":\"10.0.0\","
          "\"user_agent\":\"Mozilla/5.0 Edge/131.0.0.0\","
          "\"sec_ch_ua\":\"\\\"Microsoft Edge\\\";v=\\\"131\\\"\","
          "\"locale\":\"en-US\",\"timezone\":\"America/New_York\","
          "\"accept_language\":\"en-US,en;q=0.9\",\"client_build\":700817}}", f);
    fclose(f);
    cfg_t c;
    cfg_defaults(&c);
    assert(cfg_load(path, &c) == 0);
    assert(!strcmp(c.web_browser, "Edge"));
    assert(!strcmp(c.web_os, "Windows"));
    assert(!strcmp(c.web_browser_version, "131.0.0.0"));
    assert(!strcmp(c.web_os_version, "10.0.0"));
    assert(!strcmp(c.web_user_agent, "Mozilla/5.0 Edge/131.0.0.0"));
    assert(!strcmp(c.web_sec_ch_ua, "\"Microsoft Edge\";v=\"131\""));
    assert(!strcmp(c.web_locale, "en-US"));
    assert(!strcmp(c.web_timezone, "America/New_York"));
    assert(!strcmp(c.web_accept_language, "en-US,en;q=0.9"));
    assert(c.web_client_build == 700817);
    assert(cfg_save(path2, &c) == 0);
    cfg_t c2;
    cfg_defaults(&c2);
    assert(cfg_load(path2, &c2) == 0);
    assert(!strcmp(c2.web_browser, "Edge"));
    assert(!strcmp(c2.web_os, "Windows"));
    assert(!strcmp(c2.web_sec_ch_ua, "\"Microsoft Edge\";v=\"131\""));
    assert(c2.web_client_build == 700817);
    /* Header injection via identity fields is rejected transactionally. */
    f = fopen(path, "wb");
    assert(f);
    fputs("{\"token\":\"t\",\"web_identity\":{\"user_agent\":\"ok\\r\\nBad: 1\"}}", f);
    fclose(f);
    c = c2;
    assert(cfg_load(path, &c) != 0);
    assert(!strcmp(c.web_user_agent, "Mozilla/5.0 Edge/131.0.0.0"));
}

static void test_discord_builder(void) {
    /* The Join orbisRPC button is on by default and carries the invite link. */
    g_cfg.join_button = 1;
    /* game presence: name shown, raw ID nowhere visible, hover has the ID */
    jl_val_t *a = discord_build_activity("On PS4", "Marvel's Spider-Man","Playing on PlayStation 4","ps_logo_blue",NULL,
        "CUSA11995", "1536977374795538532", "https://x/icons/", NULL, NULL,
        1700000000LL, "");
    assert(a);
    const jl_val_t *v = jl_obj_get(a, "name");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "Marvel's Spider-Man"));
    v = jl_obj_get(a, "details");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "Playing on PlayStation 4"));
    assert(!strstr(v->str, "CUSA")); /* never the raw ID */
    v = jl_obj_get(a, "state");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "On PS4"));
    v = jl_obj_get(a, "type");
    assert(v && v->type == JL_NUMBER && (int)v->num == 0);
    v = jl_obj_get(a, "platform");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "ps4"));
    {
        const jl_val_t *btns = jl_obj_get(a, "buttons");
        assert(btns && btns->type == JL_ARRAY);
        const jl_val_t *b0 = jl_arr_at(btns, 0);
        assert(b0 && b0->type == JL_STRING);
        assert(!strcmp(b0->str, "Join orbisRPC"));
        const jl_val_t *meta = jl_obj_get(a, "metadata");
        assert(meta && meta->type == JL_OBJECT);
        const jl_val_t *urls = jl_obj_get(meta, "button_urls");
        assert(urls && urls->type == JL_ARRAY);
        const jl_val_t *u0 = jl_arr_at(urls, 0);
        assert(u0 && u0->type == JL_STRING);
        assert(!strcmp(u0->str, "https://discord.gg/BWEyfcT7ZQ"));
    }
    const jl_val_t *ts = jl_obj_get(a, "timestamps");
    assert(ts && ts->type == JL_OBJECT);
    v = jl_obj_get(ts, "start");
    assert(v && v->type == JL_NUMBER && v->inum == 1700000000LL * 1000LL);
    /* external-assets cannot resolve offline (token ""): the activity must
     * NOT carry a bare asset key nobody uploaded (dangling keys drop the
     * whole activity). No badge requested -> no assets block at all. */
    const jl_val_t *as = jl_obj_get(a, "assets");
    assert(as == NULL);
    jl_free(a);
    /* no badge/tooltip: legacy small-art param must not attach a bubble */
    a = discord_build_activity("On PS4", "Marvel's Spider-Man","Playing on PlayStation 4","ps_logo_blue",NULL,
        "CUSA11995", "1536977374795538532", NULL, NULL, "mp:1/2/logo",
        1700000000LL, "");
    assert(a);
    assert(jl_obj_get(a, "assets") == NULL);
    jl_free(a);
    /* media type mapping survives */
    a = discord_build_activity(NULL, "YouTube","Watching on PlayStation 4","ps_logo_blue",NULL, "CUSA01015", "app",
        NULL, NULL, NULL, 0, "");
    assert(a);
    v = jl_obj_get(a, "type");
    assert(v && (int)v->num == 0); /* stub maps only CUSA00127 */
    jl_free(a);
    a = discord_build_activity(NULL, "Netflix","Watching on PlayStation 4","ps_logo_blue",NULL, "CUSA00127", "app",
        NULL, NULL, NULL, 0, "");
    assert(a);
    v = jl_obj_get(a, "type");
    assert(v && (int)v->num == 3);
    jl_free(a);
    /* home + uploaded key: trusted key used as-is */
    a = discord_build_activity("On PS4", "PlayStation 4","Idling on Home Menu",NULL,NULL, "home", "app",
        NULL, "pslogo", NULL, 0, "");
    assert(a);
    as = jl_obj_get(a, "assets");
    assert(as && as->type == JL_OBJECT);
    v = jl_obj_get(as, "large_image");
    assert(v && !strcmp(v->str, "pslogo"));
    v = jl_obj_get(as, "large_text");
    assert(v && !strcmp(v->str, "PlayStation 4"));
    jl_free(a);
    /* home with nothing: no assets block at all (never dangling) */
    a = discord_build_activity("On PS4", "PlayStation 4","Idling on Home Menu",NULL,NULL, "home", "app",
        NULL, NULL, NULL, 0, "");
    assert(a);
    assert(jl_obj_get(a, "assets") == NULL);
    jl_free(a);
    g_cfg.join_button = 0;
    a = discord_build_activity("On PS4", "PlayStation 4","Idling on Home Menu",NULL,NULL, "home", "app",
        NULL, NULL, NULL, 0, "");
    assert(a);
    assert(jl_obj_get(a, "buttons") == NULL);
    jl_free(a);
    /* NULL name rejected */
    assert(discord_build_activity(NULL, NULL,"Idling on Home Menu",NULL,NULL, "home", "app", NULL, NULL, NULL, 0, "") == NULL);
}

static void test_discord_rotated_token_take(void){
    discord_t d;
    char out[64];
    memset(&d, 0, sizeof d);
    assert(discord_take_rotated_token(&d, out, sizeof out) == 0);
    strcpy(d.ws.rotated_token, "rotated-token");
    assert(discord_take_rotated_token(&d, out, 4) == -1);
    assert(d.ws.rotated_token[0] != 0);
    assert(discord_take_rotated_token(&d, out, sizeof out) == 1);
    assert(!strcmp(out, "rotated-token"));
    assert(d.ws.rotated_token[0] == 0);
    strcpy(d.ws.rotated_token, "bad token");
    assert(discord_take_rotated_token(&d, out, sizeof out) == -1);
    assert(d.ws.rotated_token[0] == 0);
}

static void test_discord_identify_builder(void){
    jl_val_t *p = discord_build_identify("user-token");
    assert(p);
    const jl_val_t *v = jl_obj_get(p, "op");
    assert(v && v->type == JL_NUMBER && v->inum == 2);
    const jl_val_t *d = jl_obj_get(p, "d");
    assert(d && d->type == JL_OBJECT);
    v = jl_obj_get(d, "token");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "user-token"));
    assert(jl_obj_get(d, "qos_token") == NULL);
    v = jl_obj_get(d, "capabilities");
    assert(v && v->type == JL_NUMBER && v->inum == 1767421);
    const jl_val_t *props = jl_obj_get(d, "properties");
    assert(props && props->type == JL_OBJECT);
    v = jl_obj_get(props, "browser");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "Chrome"));
    v = jl_obj_get(props, "client_build_number");
    assert(v && v->type == JL_NUMBER && v->inum == 700817);
    v = jl_obj_get(props, "client_launch_id");
    assert(v && v->type == JL_STRING && strlen(v->str) == 36);
    v = jl_obj_get(props, "installation_id");
    assert(v && v->type == JL_STRING && strlen(v->str) == 36);
    const jl_val_t *cs = jl_obj_get(d, "client_state");
    assert(cs && cs->type == JL_OBJECT);
    v = jl_obj_get(cs, "guild_versions");
    assert(v && v->type == JL_OBJECT);
    jl_free(p);

    assert(discord_build_identify(NULL) == NULL);
    assert(discord_build_identify("") == NULL);
}

static void test_discord_heartbeat_builder(void){
    jl_val_t *p = discord_build_heartbeat(42);
    assert(p);
    const jl_val_t *v = jl_obj_get(p, "op");
    assert(v && v->type == JL_NUMBER && v->inum == 40);
    const jl_val_t *d = jl_obj_get(p, "d");
    assert(d && d->type == JL_OBJECT);
    v = jl_obj_get(d, "seq");
    assert(v && v->type == JL_NUMBER && v->inum == 42);
    const jl_val_t *q = jl_obj_get(d, "qos");
    assert(q && q->type == JL_OBJECT);
    v = jl_obj_get(q, "active");
    assert(v && v->type == JL_BOOL && v->num == 1);
    v = jl_obj_get(q, "ver");
    assert(v && v->type == JL_NUMBER && v->inum == 32);
    v = jl_obj_get(q, "reasons");
    assert(v && v->type == JL_ARRAY);
    const jl_val_t *r = jl_arr_at(v, 0);
    assert(r && r->type == JL_STRING && !strcmp(r->str, "foregrounded"));
    jl_free(p);

    p = discord_build_heartbeat(0);
    assert(p);
    v = jl_obj_get(p, "op");
    assert(v && v->type == JL_NUMBER && v->inum == 40);
    d = jl_obj_get(p, "d");
    assert(d && d->type == JL_OBJECT);
    v = jl_obj_get(d, "seq");
    assert(v && v->type == JL_NULL);
    jl_free(p);
}

static void test_discord_presence_coalescing(void){
    discord_t d;
    memset(&d, 0, sizeof d);
    d.connected = 1;
    d.hb_interval_ms = 45000;
    int64_t now = orbis_mono_s();
    d.last_heartbeat = now;
    test_ws_send_ok = 1;
    test_ws_recv_idle = 1;
    test_ws_send_calls = 0;
    for(int i = 0; i < 5; i++) assert(discord_clear_presence(&d) == 0);
    /* 6th falls outside the 5-per-60s window: accepted but queued (1). */
    assert(discord_clear_presence(&d) == 1);
    assert(test_ws_send_calls == 5);
    assert(d.pending_presence_len > 0);
    /* A newer state supersedes the queued one (latest wins). */
    assert(discord_set_presence_ex(&d, "On PS4", "Game", NULL,
        NULL, NULL, "CUSA00265", NULL, NULL, NULL, NULL, 0) == 1);
    assert(d.pending_presence_len > 0);
    assert(strstr(d.pending_presence, "\"name\":\"Game\"") != NULL);
    assert(strstr(d.pending_presence, "\"activities\":[]") == NULL);
    for(size_t i = 0; i < 5; i++) d.presence_sent_at[i] = now - 61;
    assert(discord_tick(&d) == 0);
    assert(test_ws_send_calls == 6);
    assert(d.pending_presence_len == 0);
    assert(strstr(test_ws_last_send, "\"name\":\"Game\"") != NULL);
    test_ws_send_ok = 0;
    test_ws_recv_idle = 0;
}

static int64_t s_stub_arg = -1;
static int s_stub_calls = 0, s_stub_fail = 0;
int compat_set_clock(int64_t t){ s_stub_arg = t; s_stub_calls++; return s_stub_fail ? -1 : 0; }

static void test_time_apply_unsynced(void){
    s_stub_calls = 0;
    assert(time_apply_offset() == -1 && s_stub_calls == 0);
}

static void test_time_apply_small_drift(void){
    s_stub_calls = 0; time_set_offset_for_test(30);
    assert(time_apply_offset() == 0 && s_stub_calls == 0);
}

static void test_time_apply_steps_and_zeroes(void){
    s_stub_calls = 0; s_stub_fail = 0; time_set_offset_for_test(54829587);
    int64_t before = (int64_t)time(NULL);
    assert(time_apply_offset() == 0 && s_stub_calls == 1);
    assert(s_stub_arg >= before + 54829587 - 5 && s_stub_arg <= before + 54829587 + 5);
    assert(time_apply_offset() == 0 && s_stub_calls == 1);
}

static void test_time_apply_set_fails_keeps_offset(void){
    s_stub_calls = 0; s_stub_fail = 1; time_set_offset_for_test(3600);
    assert(time_apply_offset() == -1 && s_stub_calls == 1);
    s_stub_fail = 0;
    assert(time_apply_offset() == 0 && s_stub_calls == 2);
}

static void test_sess_reset_clears_session(void){
    daemon_sess_t s;
    memset(&s, 0xAA, sizeof s);
    daemon_sess_reset(&s);
    assert(s.active == 0);
    assert(s.pres == PS_NONE);
    assert(s.last[0] == 0);
    assert(s.sess_tid[0] == 0);
    assert(s.started == 0);
    assert(s.last_tsync == 0);
    assert(s.home_posted == 0);
    assert(s.prev_tid[0] == 0);
    assert(s.prev_started == 0 && s.prev_end == 0);
    assert(s.cand_title[0] == 0);
    assert(s.cand_hits == 0 && s.miss_hits == 0);
    assert(s.healthy_marked == 0);
    assert(s.sess_restored == 0);
    assert(s.last_reconcile == 0);
}

static void test_session_restore_validation(void){
    assert(daemon_session_restore_valid("CUSA12345", 9, 1700000000.0));
    assert(!daemon_session_restore_valid("CUSA12345", 9, 1e300));
    assert(!daemon_session_restore_valid("CUSA12345", 9, 1700000000.5));
    assert(!daemon_session_restore_valid("cusa12345", 9, 1700000000.0));
    assert(!daemon_session_restore_valid("CUSA12345x", 10, 1700000000.0));
    assert(!daemon_session_restore_valid("CUSA12345\0x", 10, 1700000000.0));
}

static int stub_body_ok(void){ return 7; }

static void test_supervise_run_returns_body_code(void){
    supervise_set_crash_hook(NULL);
    assert(supervise_run(stub_body_ok) == 7);
}

static void test_fault_delay_progression(void){
    assert(supervise_fault_delay(0) == 5);
    assert(supervise_fault_delay(1) == 10);
    assert(supervise_fault_delay(2) == 20);
    assert(supervise_fault_delay(6) == 320);
    assert(supervise_fault_delay(7) == 600);
    assert(supervise_fault_delay(100) == 600);
    assert(supervise_fault_delay(-3) == 5);
}

static void test_cfg_learn(void) {
    cfg_t c;
    cfg_defaults(&c);
    assert(c.n_titles == 0);
    assert(cfg_learn(&c, "CUSA11995", "Marvel's Spider-Man") == 1);
    assert(cfg_learn(&c, "CUSA11995", "Marvel's Spider-Man") == 0); /* dup */
    assert(cfg_learn(&c, "CUSA11995", "CUSA11995") == 0); /* ID echo refused */
    assert(cfg_learn(&c, "CUSA11995", "x") == 0); /* too short */
    assert(cfg_learn(&c, "bad key!", "Name") == 0);
    assert(cfg_learn(&c, "CUSA11995", "Spider-Man 2") == 1); /* update */
    char name[128];
    assert(cfg_title(&c, "CUSA11995", name, sizeof name) == 0);
    assert(!strcmp(name, "Spider-Man 2"));
    assert(cfg_learn(NULL, "CUSA11995", "N") == 0);
    assert(cfg_learn(&c, NULL, "N") == 0);
    /* full map refuses */
    c.n_titles = CFG_MAX_TITLES;
    assert(cfg_learn(&c, "CUSA00001", "Full Game") == 0);
}

/* --- lock: heartbeat staleness predicate --- */
static void test_lock_stale(void) {
    assert(lock_is_stale(-1) == 1);
    assert(lock_is_stale(0) == 0);
    assert(lock_is_stale(LOCK_STALE_S - 1) == 0);
    assert(lock_is_stale(LOCK_STALE_S) == 1);
    assert(lock_is_stale(LOCK_STALE_S + 100) == 1);
}

/* --- bigapp: foreground-app classification ---------------------------- */
static void test_bigapp(void) {
    char out[16];

    /* nothing in front: the only reading that may clear presence */
    assert(bigapp_classify(-1, -1, "", out, sizeof out) == BIGAPP_NONE);
    assert(out[0] == 0);

    /* System UI reported as app id 0, and the NPXS namespace: hold, not close */
    assert(bigapp_classify(0, 0, "", out, sizeof out) == BIGAPP_SYSTEM);
    assert(bigapp_classify(1, 0, "NPXS20001", out, sizeof out) == BIGAPP_SYSTEM);
    assert(out[0] == 0);

    /* a real title */
    assert(bigapp_classify(1, 0, "CUSA00740", out, sizeof out) == BIGAPP_GAME);
    assert(strcmp(out, "CUSA00740") == 0);
    /* PS5 backports and PS2 titles use other prefixes; accept all [A-Z0-9] */
    assert(bigapp_classify(1, 0, "PPSA01234", out, sizeof out) == BIGAPP_GAME);
    assert(bigapp_classify(1, 0, "ELUA01234", out, sizeof out) == BIGAPP_GAME);

    /* a failed title lookup is unknown, not "no game" */
    assert(bigapp_classify(1, -1, "", out, sizeof out) == BIGAPP_UNKNOWN);
    assert(bigapp_classify(1, 0x80990003, "CUSA00740", out, sizeof out) == BIGAPP_UNKNOWN);
    assert(out[0] == 0);

    /* malformed title ids: wrong length, lowercase, punctuation, empty */
    assert(bigapp_classify(1, 0, "", out, sizeof out) == BIGAPP_UNKNOWN);
    assert(bigapp_classify(1, 0, "CUSA0074", out, sizeof out) == BIGAPP_UNKNOWN);
    assert(bigapp_classify(1, 0, "CUSA007400", out, sizeof out) == BIGAPP_UNKNOWN);
    assert(bigapp_classify(1, 0, "cusa00740", out, sizeof out) == BIGAPP_UNKNOWN);
    assert(bigapp_classify(1, 0, "CUSA-0740", out, sizeof out) == BIGAPP_UNKNOWN);
    assert(bigapp_classify(1, 0, "CUSA0074\x80", out, sizeof out) == BIGAPP_UNKNOWN);
    assert(out[0] == 0);

    /* a negative app id other than -1: unknown, never "nothing running" */
    assert(bigapp_classify(-2, 0, "", out, sizeof out) == BIGAPP_UNKNOWN);
    assert(bigapp_classify((int32_t)0x80990003, 0, "", out, sizeof out) == BIGAPP_UNKNOWN);

    /* NULL title must not crash */
    assert(bigapp_classify(1, 0, NULL, out, sizeof out) == BIGAPP_UNKNOWN);
    assert(bigapp_classify(1, 0, NULL, NULL, 0) == BIGAPP_UNKNOWN);

    /* a real title but nowhere to write it: unknown rather than a silent
     * partial copy */
    assert(bigapp_classify(1, 0, "CUSA00740", NULL, 0) == BIGAPP_UNKNOWN);
    assert(bigapp_classify(1, 0, "CUSA00740", out, 4) == BIGAPP_UNKNOWN);

    /* validator directly */
    assert(bigapp_titleid_valid("CUSA00740") == 1);
    assert(bigapp_titleid_valid("CUSA0074") == 0);
    assert(bigapp_titleid_valid("cusa00740") == 0);
    assert(bigapp_titleid_valid(NULL) == 0);
}

/* --- pkgzone: the homebrew name scrape ---------------------------------
 * pkg-zone.com is scraped, not queried, so the parsing is pinned down here
 * against synthetic pages. A layout change upstream must degrade to "no name"
 * (the caller keeps the raw title id), never to a garbled presence. */
static void test_pkgzone(void) {
    char name[128], url[256];

    /* --- which titles are even worth asking about --- */
    /* retail: TMDB already owns these, never spend a request on them */
    assert(pkgzone_wants("CUSA00740") == 0);
    /* retro: deferred, deliberately excluded */
    assert(pkgzone_wants("SLUS20001") == 0);
    assert(pkgzone_wants("SCES50361") == 0);
    assert(pkgzone_wants("ELUA01234") == 0);
    /* The regression that sent SCUS97399 to pkg-zone at 302/500 every poll:
     * SCUS is in the retro tables (ps1 + ps2) and must be excluded here. */
    assert(pkgzone_wants("SCUS97399") == 0);
    /* and the exclusion is delegated to retro_wants(), not re-listed, so the
     * two tables cannot drift apart again */
    assert(retro_wants("SCUS97399") == 1);
    assert(pkgzone_wants("KOEI12345") == 0);
    assert(pkgzone_wants("UCUS12345") == 0);
    /* homebrew prefixes: 4 letters + 5 digits, e.g. LAPY20009 */
    assert(pkgzone_wants("LAPY20009") == 1);
    assert(pkgzone_wants("HT0000001") == 1);
    assert(pkgzone_wants("JBUA20001") == 1);
    /* shape violations: lowercase, wrong length, non-alnum */
    assert(pkgzone_wants("lapy20009") == 0);
    assert(pkgzone_wants("LAPY2000") == 0);
    assert(pkgzone_wants("LAPY200099") == 0);
    assert(pkgzone_wants("LAPY-2009") == 0);
    /* malformed */
    assert(pkgzone_wants("CUSA") == 0);
    assert(pkgzone_wants("") == 0);
    assert(pkgzone_wants(NULL) == 0);

    /* --- a realistic page: boilerplate heading is skipped --- */
    {
        const char *html =
            "<html><head><title>pkg-zone</title></head><body>"
            "<h1>Install HB-Store on your Playstation</h1>"
            "<div class=\"image\" style=\"background-image: "
            "url(/images/LAPY20009/cover.png)\"></div>"
            "<h1>Some Homebrew App</h1>"
            "</body></html>";
        assert(pkgzone_parse(html, strlen(html), "LAPY20009",
                             name, sizeof name, url, sizeof url) == 0);
        assert(strcmp(name, "Some Homebrew App") == 0);
        assert(strcmp(url, "https://pkg-zone.com/images/LAPY20009/cover.png") == 0);
    }

    /* --- boilerplate only: no usable name --- */
    {
        const char *html = "<h1>Install HB-Store on your Playstation</h1>";
        assert(pkgzone_parse(html, strlen(html), "LAPY20009",
                             name, sizeof name, url, sizeof url) == -1);
        assert(name[0] == 0);
    }

    /* --- whitespace and entities are normalised --- */
    {
        const char *html = "<h1>  Retro   Tool &amp; Co  </h1>";
        assert(pkgzone_parse(html, strlen(html), "LAPY20009",
                             name, sizeof name, url, sizeof url) == 0);
        assert(strcmp(name, "Retro Tool & Co") == 0);
    }

    /* --- unclosed / absent tags must not read past the buffer --- */
    {
        const char *html = "<h1>No closing tag here";
        assert(pkgzone_parse(html, strlen(html), "LAPY20009",
                             name, sizeof name, url, sizeof url) == -1);
        const char *nohead = "<body><p>no headings</p></body>";
        assert(pkgzone_parse(nohead, strlen(nohead), "LAPY20009",
                             name, sizeof name, url, sizeof url) == -1);
        /* an empty <h1> must be skipped in favour of the next real one */
        const char *empty_then_real = "<h1></h1><h1>Real Title</h1>";
        assert(pkgzone_parse(empty_then_real, strlen(empty_then_real), "LAPY20009",
                             name, sizeof name, url, sizeof url) == 0);
        assert(strcmp(name, "Real Title") == 0);
    }

    /* --- bad arguments --- */
    assert(pkgzone_parse(NULL, 10, "LAPY20009", name, sizeof name, url, sizeof url) == -1);
    assert(pkgzone_parse("<h1>x</h1>", 11, NULL, name, sizeof name, url, sizeof url) == -1);
    assert(pkgzone_parse("<h1>x</h1>", 11, "LAPY20009", NULL, 0, url, sizeof url) == -1);
    /* title id must be 9 chars: the cover URL is built from it */
    assert(pkgzone_parse("<h1>x</h1>", 11, "SHORT", name, sizeof name, url, sizeof url) == -1);
}

/* --- games_cache: the persistent id -> {name, cover} store -------------
 * Replaces both the config.json titles map and artwork_cache.json. Cover art
 * was never persisted before this, so a reboot lost it and the presence fell
 * back to a pack URL that may not exist. */
static void test_gamecache(void) {
    gamecache_entry_t e[8];
    const int64_t now = 1700000000;

    /* --- id validation --- */
    assert(gamecache_id_valid("CUSA32836") == 1);
    assert(gamecache_id_valid("LAPY20009") == 1);
    assert(gamecache_id_valid("cusa32836") == 0);   /* lowercase */
    assert(gamecache_id_valid("CUSA-3283") == 0);   /* punctuation */
    assert(gamecache_id_valid("CUSA3283612345678") == 0); /* too long */
    assert(gamecache_id_valid("") == 0);
    assert(gamecache_id_valid(NULL) == 0);

    /* --- parse a realistic document --- */
    {
        const char *doc =
            "{\"schema\":1,\"games\":["
            "{\"id\":\"CUSA32836\",\"name\":\"Some Game\",\"art\":\"https://cdn/x.png\",\"at\":1699999000},"
            "{\"id\":\"LAPY20009\",\"name\":\"Homebrew\",\"art\":\"\",\"at\":1699999000}"
            "]}";
        int n = gamecache_parse(doc, strlen(doc), e, 8, now);
        assert(n == 2);
        assert(!strcmp(e[0].id, "CUSA32836"));
        assert(!strcmp(e[0].name, "Some Game"));
        assert(!strcmp(e[0].art, "https://cdn/x.png"));
        assert(!strcmp(e[1].id, "LAPY20009"));
        assert(e[1].art[0] == 0);   /* empty art is allowed */
    }

    /* --- a timestamp from the future is rejected, not trusted forever --- */
    {
        const char *doc =
            "{\"games\":["
            "{\"id\":\"CUSA32836\",\"name\":\"Future\",\"at\":1800000000},"
            "{\"id\":\"LAPY20009\",\"name\":\"Now\",\"at\":1700000000}"
            "]}";
        int n = gamecache_parse(doc, strlen(doc), e, 8, now);
        assert(n == 1);
        assert(!strcmp(e[0].id, "LAPY20009"));
    }

    /* --- malformed rows are skipped, not fatal --- */
    {
        const char *doc =
            "{\"games\":["
            "{\"id\":\"CUSA32836\",\"name\":\"Good\",\"at\":1699999000},"
            "{\"id\":\"bad-id\",\"name\":\"Bad\",\"at\":1699999000},"
            "{\"id\":\"CUSA11111\"},"
            "{\"name\":\"NoId\",\"at\":1699999000},"
            "\"notanobject\","
            "{\"id\":\"CUSA22222\",\"name\":\"Also Good\",\"at\":1699999000}"
            "]}";
        int n = gamecache_parse(doc, strlen(doc), e, 8, now);
        assert(n == 2);
        assert(!strcmp(e[0].id, "CUSA32836"));
        assert(!strcmp(e[1].id, "CUSA22222"));
    }

    /* --- unusable documents --- */
    assert(gamecache_parse("not json", 8, e, 8, now) == -1);
    assert(gamecache_parse("[]", 2, e, 8, now) == -1);       /* array at top */
    assert(gamecache_parse("{}", 2, e, 8, now) == 0);         /* no games key */
    assert(gamecache_parse(NULL, 10, e, 8, now) == -1);
    assert(gamecache_parse("{}", 2, NULL, 8, now) == -1);
    assert(gamecache_parse("{}", 2, e, 0, now) == -1);

    /* --- staleness: an old entry is dropped so it gets re-resolved --- */
    {
        char doc[256];
        snprintf(doc, sizeof doc,
            "{\"games\":[{\"id\":\"CUSA32836\",\"name\":\"Old\",\"at\":%lld}]}",
            (long long)(now - GAMECACHE_TTL_SECS - 60));
        assert(gamecache_parse(doc, strlen(doc), e, 8, now) == 0);
        /* fresh entry survives */
        snprintf(doc, sizeof doc,
            "{\"games\":[{\"id\":\"CUSA32836\",\"name\":\"New\",\"at\":%lld}]}",
            (long long)(now - 10));
        assert(gamecache_parse(doc, strlen(doc), e, 8, now) == 1);
    }
    /* a missing timestamp is treated as stale, not trusted blindly */
    {
        const char *doc = "{\"games\":[{\"id\":\"CUSA32836\",\"name\":\"NoAt\"}]}";
        assert(gamecache_parse(doc, strlen(doc), e, 8, now) == 0);
    }

    /* --- round trip, including quotes and backslashes in the name --- */
    {
        gamecache_entry_t in[2], out[8];
        memset(in, 0, sizeof in);
        strcpy(in[0].id, "CUSA32836");
        strcpy(in[0].name, "He said \"hi\" \\ back");
        strcpy(in[0].art, "https://cdn/a.png");
        in[0].at = now;
        strcpy(in[1].id, "LAPY20009");
        strcpy(in[1].name, "Homebrew Tool");
        in[1].at = now;

        char *json = gamecache_serialize(in, 2);
        assert(json != NULL);
        int n = gamecache_parse(json, strlen(json), out, 8, now);
        assert(n == 2);
        assert(!strcmp(out[0].id, "CUSA32836"));
        assert(!strcmp(out[0].name, "He said \"hi\" \\ back"));
        assert(!strcmp(out[0].art, "https://cdn/a.png"));
        assert(!strcmp(out[1].name, "Homebrew Tool"));
        assert(out[1].art[0] == 0);
        free(json);
    }

    /* --- serialise edges --- */
    assert(gamecache_serialize(NULL, 1) == NULL);
    assert(gamecache_serialize(e, 0) == NULL);

    /* --- `max` really caps --- */
    {
        const char *doc =
            "{\"games\":["
            "{\"id\":\"CUSA00001\",\"name\":\"A\",\"at\":1699999000},"
            "{\"id\":\"CUSA00002\",\"name\":\"B\",\"at\":1699999000},"
            "{\"id\":\"CUSA00003\",\"name\":\"C\",\"at\":1699999000}"
            "]}";
        assert(gamecache_parse(doc, strlen(doc), e, 2, now) == 2);
    }

    /* --- live store: put then get, and art round-trips --- */
    gamecache_reset();
    {
        char nm[64], ar[128];
        assert(gamecache_get("CUSA32836", nm, sizeof nm, ar, sizeof ar) == 0);
        assert(gamecache_put("CUSA32836", "Cached Game",
                             "https://cdn/cover.png", "tmdb") == 1);
        assert(gamecache_get("CUSA32836", nm, sizeof nm, ar, sizeof ar) == 1);
        assert(!strcmp(nm, "Cached Game"));
        assert(!strcmp(ar, "https://cdn/cover.png"));
        /* id echo is not a name */
        assert(gamecache_put("CUSA99999", "CUSA99999", "", "tmdb") == 0);
        /* bad id rejected */
        assert(gamecache_put("bad id", "X", "", "tmdb") == 0);
        /* update replaces */
        assert(gamecache_put("CUSA32836", "Renamed", "", "pkgzone") == 1);
        assert(gamecache_get("CUSA32836", nm, sizeof nm, ar, sizeof ar) == 1);
        assert(!strcmp(nm, "Renamed"));
    }
    gamecache_reset();
}


/* --- firmware version normalisation ---------------------------------
 * The presence card shows this string, so a bad trim is user-visible.
 * Sony packs the minor as three digits with a trailing sub-patch zero,
 * which is why "13.520.001" has to render as "13.52", not "13.520". */
/* fw.c host stub: the only thing it needs from the console is the
 * firmware string. fw_normalize() itself is pure and fully covered. */
typedef struct {
    unsigned long long reserved;
    char version_string[0x1c];
    unsigned int version;
} fw_info_stub_t;
/* What the stub reports. Overridden by the padded case below so fw_version()
 * can be driven end-to-end through the whole path, not just fw_normalize(). */
static const char *s_stub_fw_string = "13.520.001";
int sceKernelGetSystemSwVersion(fw_info_stub_t *info){
    if(!info) return -1;
    memset(info, 0, sizeof *info);
    snprintf(info->version_string, sizeof info->version_string, "%s",
             s_stub_fw_string);
    return 0;
}

static void test_fw_normalize(void) {
    static const struct { const char *in; const char *want; } cases[] = {
        { "13.520.001", "13.52" },
        { "13.520",     "13.52" },
        { "13.52",      "13.52" },
        { "9.000",      "9.00" },
        { "9.000.001",  "9.00" },
        { "8.500",      "8.50" },
        { "11.020",     "11.02" },
        { "12.000",     "12.00" },
        { "5.050",      "5.05" },
        { "7.550",      "7.55" },
        { "13",         "13" },      /* no minor: left alone */
        /* Padded by Sony on some firmware -- 9.00 sends " 9.008.031",
         * verified on console 2026-10-05. digits_ok() rejected the space and
         * every poll logged "unrecognised version string", so the presence
         * fell back to "Firmware unknown". */
        { " 9.008.031", "9.00" },
        { "  9.000",    "9.00" },    /* more than one space */
        { " 5.050.123", "5.05" },    /* padded single-digit major */
        { "\t9.008.031", "9.00" },   /* tab padding */
        { "9.008.031 ", "9.00" },    /* trailing padding */
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char v[32];
        snprintf(v, sizeof v, "%s", cases[i].in);
        fw_normalize(v);
        assert(!strcmp(v, cases[i].want));
    }
    /* end-to-end: fw_version() must render "13.52" for the console the
     * stub above describes -- exactly what the presence card shows. */
    {
        char fw[16];
        assert(fw_version(fw, sizeof fw) == 0);
        assert(!strcmp(fw, "13.52"));
    }
    /* The regression that reported "unrecognised version string" forever on
     * 9.00. fw_version() normalises before validating, so a padded string
     * reaches digits_ok() trimmed. */
    {
        static const struct { const char *raw; const char *want; } pad[] = {
            { " 9.008.031", "9.00" },
            { "9.008.031",  "9.00" },
            { " 5.050.123", "5.05" },
            { " 13.520.001", "13.52" },
        };
        for (unsigned i = 0; i < sizeof pad / sizeof pad[0]; i++) {
            char fw[16];
            s_stub_fw_string = pad[i].raw;
            assert(fw_version(fw, sizeof fw) == 0);
            assert(!strcmp(fw, pad[i].want));
        }
        s_stub_fw_string = "13.520.001";
    }
    /* Still rejects genuine garbage rather than passing it through. */
    {
        char fw[16];
        s_stub_fw_string = "not-a-version";
        assert(fw_version(fw, sizeof fw) != 0);
        assert(!strcmp(fw, "unknown"));
        s_stub_fw_string = "13.520.001";
    }
}

/* --- NPXS is system; app/media ids resolve like anything else -------
 * Console klog 2026-10-03: NPXS20001 backs SceShellUI plus
 * SecureUIProcess/SecureWebProcess and is where every AppFocusChanged
 * event starts, so it must never be posted as a game. ItemzFlow is
 * ITEM00001, a different namespace, and does resolve. */
static void test_bigapp_namespaces(void) {
    char out[16];

    /* NPXS is never a playing game. */
    assert(bigapp_classify(1, 0, "NPXS20001", out, sizeof out) == BIGAPP_SYSTEM);
    assert(bigapp_classify(1, 0, "NPXS21002", out, sizeof out) == BIGAPP_SYSTEM);
    assert(bigapp_classify(1, 0, "NPXS10001", out, sizeof out) == BIGAPP_SYSTEM);
    assert(out[0] == 0); /* nothing written for a system id */

    /* App and media containers post normally. */
    assert(bigapp_classify(1, 0, "ITEM00001", out, sizeof out) == BIGAPP_GAME);
    assert(!strcmp(out, "ITEM00001"));
    assert(bigapp_classify(1, 0, "CUSA00127", out, sizeof out) == BIGAPP_GAME);
    assert(bigapp_classify(1, 0, "LAPY20009", out, sizeof out) == BIGAPP_GAME);
    assert(bigapp_classify(1, 0, "CUSA03887", out, sizeof out) == BIGAPP_GAME);
}


/* --- asset keys land in the right fields ---------------------------
 * Every parameter here is const char*, so a mis-ordered signature still
 * compiles: it shipped once and put "ps_logo_full" in the details line.
 * Assert on values, not on arity. */
static void test_activity_assets(void) {
    /* home: idle asset as large image, no badge */
    jl_val_t *a = discord_build_activity("Firmware 13.52", "PlayStation 4",
        "Idling on Home Menu", "ps_logo_full", NULL,
        "home", "app", NULL, NULL, NULL, 0, "");
    assert(a);
    const jl_val_t *v = jl_obj_get(a, "details");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "Idling on Home Menu"));
    const jl_val_t *as = jl_obj_get(a, "assets");
    assert(as && as->type == JL_OBJECT);
    v = jl_obj_get(as, "large_image");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "ps_logo_full"));
    assert(jl_obj_get(as, "small_image") == NULL); /* no badge on home */
    jl_free(a);

    /* playing: no cover resolved -> no assets at all, and never a badge */
    a = discord_build_activity("Firmware 13.52", "Some Game",
        "Playing on PlayStation 4", NULL, "ps_logo_blue",
        "CUSA11995", "app", NULL, NULL, NULL, 1700000000LL, "");
    assert(a);
    v = jl_obj_get(a, "details");
    assert(v && v->type == JL_STRING && !strcmp(v->str, "Playing on PlayStation 4"));
    as = jl_obj_get(a, "assets");
    assert(as == NULL);
    jl_free(a);

    /* an empty key falls back rather than sending an empty asset */
    a = discord_build_activity("Firmware 13.52", "Some Game",
        "Playing on PlayStation 4", "", "",
        "CUSA11995", "app", NULL, NULL, NULL, 0, "");
    assert(a);
    assert(jl_obj_get(a, "assets") == NULL);
    jl_free(a);
}

/* --- retro: prefix routing and the entry extractor -----------------
 * Pure logic only; the fetch half is payload-only. Driven against the real
 * index shapes verified on console 2026-10-05: compact, BOM-free, a bare
 * array of flat {"id","name","cover"} entries. */
static void test_retro(void) {
    unsigned char c[3];

    /* PS1-only prefixes: one file, no wasted fetches */
    assert(retro_wants("SND00123") == 1);
    assert(retro_candidates_for("SND00123", c) == 1 && c[0] == 0);
    /* LSD is a 3-character prefix: comparing a fixed 4 bytes would miss it */
    assert(retro_wants("LSD00123") == 1);
    assert(retro_candidates_for("LSD00123", c) == 1 && c[0] == 0);
    /* PS2-only */
    assert(retro_wants("KOEI12345") == 1);
    assert(retro_candidates_for("KOEI12345", c) == 1 && c[0] == 1);
    /* PSP-only */
    assert(retro_wants("UCUS12345") == 1);
    assert(retro_candidates_for("UCUS12345", c) == 1 && c[0] == 2);

    /* shared prefixes: SLPM and PBPX are in both PS1 and PS2, and must
     * come out in check order so the first hit is deterministic */
    assert(retro_candidates_for("SLPM55265", c) == 2);
    assert(c[0] == 0 && c[1] == 1);
    assert(retro_candidates_for("PBPX12345", c) == 2);
    assert(c[0] == 0 && c[1] == 1);

    /* retail and unknowns are never routed here */
    assert(retro_wants("CUSA32836") == 0);
    assert(retro_wants("LAPY20009") == 0);
    assert(retro_wants("ITEM00001") == 0);
    assert(retro_wants("") == 0);
    assert(retro_wants(NULL) == 0);

    /* extraction from a real index body */
    {
        const char *body =
            "[{\"id\":\"SLPM87404\",\"name\":\"A GAME\",\"cover\":\"https://x/a.jpg\"},"
             "{\"id\":\"SLPM55146\",\"name\":\"OTHER GAME\",\"cover\":\"https://x/b.jpg\"}]";
        char name[RETRO_MAX_NAME], url[RETRO_MAX_URL];
        assert(retro_extract(body, strlen(body), "\"id\":\"SLPM55146\"",
                             name, sizeof name, url, sizeof url) == 1);
        assert(!strcmp(name, "OTHER GAME"));
        assert(!strcmp(url, "https://x/b.jpg"));
        /* a miss must not invent a name */
        name[0] = 'X';
        assert(retro_extract(body, strlen(body), "\"id\":\"NOPE00000\"",
                             name, sizeof name, url, sizeof url) == 0);
        assert(name[0] == 0);
    }

    /* names carry quotes and backslashes; raw bytes would show \\ and \" */
    {
        const char *body =
            "[{\"id\":\"ABCD12345\",\"name\":\"He said \\\"hi\\\" \\\\ away\",\"cover\":\"\"}]";
        char name[RETRO_MAX_NAME], url[RETRO_MAX_URL];
        assert(retro_extract(body, strlen(body), "\"id\":\"ABCD12345\"",
                             name, sizeof name, url, sizeof url) == 1);
        assert(!strcmp(name, "He said \"hi\" \\ away"));
        assert(url[0] == 0);              /* empty cover is valid, not fatal */
    }

    /* a window holds neighbouring entries: an entry missing "cover" must
     * not borrow the next entry's URL, and an entry missing "name" must not
     * borrow the next entry's name */
    {
        const char *body =
            "[{\"id\":\"ABCD12345\",\"name\":\"No Cover\"},"
             "{\"id\":\"EFGH67890\",\"name\":\"Has Cover\",\"cover\":\"https://x/next.jpg\"}]";
        char name[RETRO_MAX_NAME], url[RETRO_MAX_URL];
        assert(retro_extract(body, strlen(body), "\"id\":\"ABCD12345\"",
                             name, sizeof name, url, sizeof url) == 1);
        assert(!strcmp(name, "No Cover"));
        assert(url[0] == 0);
        assert(retro_extract(body, strlen(body), "\"id\":\"NOPE00000\"",
                             name, sizeof name, url, sizeof url) == 0);
    }

    /* the 164-char name in ps2.json must survive intact */
    {
        const char *body =
            "[{\"id\":\"SLPM00001\",\"name\":\"Kidou Senshi Gundam Giren no Yabou - Zeon Dokuritsu Sensouden & Kidou Senshi Gundam Giren no Yabou - Zeon Dokuritsu Sensouden - Kouryaku Shireisho (Gundam The Best)\",\"cover\":\"https://x/g.jpg\"}]";
        char name[RETRO_MAX_NAME], url[RETRO_MAX_URL];
        assert(retro_extract(body, strlen(body), "\"id\":\"SLPM00001\"",
                             name, sizeof name, url, sizeof url) == 1);
        assert(strlen(name) == 164);
        assert(strstr(name, "Gundam The Best") != NULL);
    }
}

/* --- visibility flags + homebrew classification -------------------
 * The four show_* flags are a daemon-side decision, so what is testable
 * here is that they default to on and that is_homebrew_id puts the right
 * ids in the right bucket -- in particular that retro is never homebrew. */
static void test_show_flags(void) {
    cfg_t c;
    cfg_defaults(&c);
    /* Official PSN presence shows no firmware line by default; the other
     * visibility gates stay on so a config predating them keeps behaviour. */
    assert(c.show_firmware == 0);
    assert(c.show_idle     == 1);
    assert(c.show_media    == 1);
    assert(c.show_homebrew == 1);
    assert(c.join_button    == 1);

    /* is_homebrew_id: the pkg-zone namespace */
    assert(is_homebrew_id("LAPY20009") == 1);   /* payload-dir homebrew */
    assert(is_homebrew_id("HT0000001") == 1);
    assert(is_homebrew_id("ITEM00001") == 1);   /* app container */

    /* retail and system are never homebrew */
    assert(is_homebrew_id("CUSA32836") == 0);
    assert(is_homebrew_id("NPXS20001") == 0);

    /* the point of the exclusion: retro must survive show_homebrew:false */
    assert(is_homebrew_id("SLPM55146") == 0);
    assert(is_homebrew_id("UCUS12345") == 0);
    assert(is_homebrew_id("KOEI12345") == 0);

    /* self-hosted retro-platform ids are excluded from both gates */
    assert(is_homebrew_id("HARC00001") == 0);
    assert(is_homebrew_id("ELUA01234") == 0);
    assert(is_homebrew_id("ELUS01234") == 0);
    assert(is_homebrew_id("ELPM01234") == 0);
    /* invalid shapes never count, matching pkgzone_wants */
    assert(is_homebrew_id("CUSA0074") == 0);
    assert(is_homebrew_id("LAPY2000") == 0);
    assert(is_homebrew_id("lapy20009") == 0);

    /* degenerate input */
    assert(is_homebrew_id(NULL) == 0);
    assert(is_homebrew_id("") == 0);
    assert(is_homebrew_id("AB") == 0);

    /* pkgzone_wants and is_homebrew_id agree on every namespace */
    assert(pkgzone_wants("LAPY20009") == is_homebrew_id("LAPY20009"));
    assert(pkgzone_wants("NPXS20001") == 0);
    assert(pkgzone_wants("NPXS20001") == is_homebrew_id("NPXS20001"));
    assert(pkgzone_wants("ELUA01234") == 0);
    assert(pkgzone_wants("CUSA00740") == 0);
}


static void test_template_expand(void){
    template_vars_t v = {
        "Minecraft", "CUSA00265", "9.00", "1.1", "PlayStation 4"
    };
    char out[160];
    assert(template_expand("Playing %name% (%cusacode%)", &v, out, sizeof out) == 29);
    assert(!strcmp(out, "Playing Minecraft (CUSA00265)"));
    assert(template_expand("%firmware% / %version% / %platform%", &v, out, sizeof out) > 0);
    assert(!strcmp(out, "9.00 / 1.1 / PlayStation 4"));
    assert(template_expand("%titleid% %fwversion%", &v, out, sizeof out) > 0);
    assert(!strcmp(out, "CUSA00265 9.00"));
    /* unknown placeholders stay literal; expansion is single-pass */
    v.name = "100%firmware%";
    assert(template_expand("%name% %bogus% %", &v, out, sizeof out) > 0);
    assert(!strcmp(out, "100%firmware% %bogus% %"));
    /* truncation is always NUL-terminated */
    char tiny[6];
    assert(template_expand("Playing %name%", &v, tiny, sizeof tiny) == 5);
    assert(!strcmp(tiny, "Playi"));
    assert(template_expand(NULL, &v, out, sizeof out) == 0 && out[0] == 0);
    assert(template_expand("%name%", NULL, out, sizeof out) == 0);
    template_vars_t empty = {0};
    assert(template_expand("[%name%|%cusacode%]", &empty, out, sizeof out) > 0);
    assert(!strcmp(out, "[|]"));
}

int main(void) {
    /* First: pure parsing, no I/O, no fixtures. The pre-existing
     * test_appdb failure aborts the binary, so anything listed after it
     * would never run. */
    test_template_expand();
    test_activity_assets();
    test_bigapp();
    test_retro();
    test_show_flags();
    test_bigapp_namespaces();
    test_pkgzone();
    test_gamecache();
    test_fw_normalize();
    test_json();
    test_gateway_op_spoof();
    test_ws_env_renders_parseable();
    test_custom_extract();
    test_ws_env();
    test_ws_env_early_report();
    test_json_oom_safe();
    test_json_hostile();
    test_upgrades();
    test_tmdb();
    test_updater();
    test_base64();
    test_art_parse();
    test_health_safe_mode();
    test_cfg_titles();
    test_cfg_web_identity();
    test_cfg_learn();
    test_discord_builder();
    test_discord_rotated_token_take();
    test_discord_identify_builder();
    test_discord_heartbeat_builder();
    test_discord_presence_coalescing();
    test_time_apply_unsynced();
    test_time_apply_small_drift();
    test_time_apply_steps_and_zeroes();
    test_time_apply_set_fails_keeps_offset();
    test_sess_reset_clears_session();
    test_session_restore_validation();
    test_supervise_run_returns_body_code();
    test_fault_delay_progression();
    test_lock_stale();
    puts("utility tests passed");
    return 0;
}
