/* ws_env.h - streaming envelope + READY token extraction for gateway frames.
 *
 * Discord READY is ~12 MB, almost all of it the "d" object. The daemon only
 * needs the top-level envelope (op/s/t) and, when the event is READY, the
 * server-issued "auth_token" (rotation) and "qos_token" (derived QoS block)
 * if Discord sent them. Frames larger than WS_BODY_MAX are streamed through
 * this scanner so a 12 MB READY costs a fixed 2 KB window instead of tens of
 * MB of heap.
 *
 * Pure logic (no sockets/TLS/PS4 headers): host tests compile it directly.
 */
#ifndef ORBISRPC_WS_ENV_H
#define ORBISRPC_WS_ENV_H

#include <stddef.h>

#define WS_ENV_WINDOW 2048
#define WS_ENV_QOS_TOKEN_CAP 2048

typedef struct {
    char win[WS_ENV_WINDOW];   /* payload prefix for op/s/t */
    size_t winlen;
    int have_op, have_s, have_t;
    char op[32];
    char s[32];
    char t[64];
    /* READY credentials, captured while streaming (may sit past the window). */
    int have_auth_token;
    char auth_token[512];
    int have_qos_token;
    char qos_token[WS_ENV_QOS_TOKEN_CAP];
    /* Incremental JSON lexer state. */
    int json_depth, in_string, escaped;
    int string_depth, string_overflow;
    int auth_state;            /* 0 scanning, 1 expect ':', 2 expect value, 3 value */
    int cap_field;             /* 0 none, 1 auth_token, 2 qos_token */
    size_t string_len, auth_len, qos_len;
    char string[32];
} ws_env_t;

void ws_env_init(ws_env_t *e);
void ws_env_feed(ws_env_t *e, const unsigned char *p, size_t n);
int ws_env_complete(const ws_env_t *e);
int ws_env_is_ready(const ws_env_t *e);
/* Copy and consume the captured READY token. Returns 1 copied, 0 absent or
 * not READY, -1 output too small (token retained). */
int ws_env_take_auth_token(ws_env_t *e, char *out, size_t cap);
/* Same for READY.qos_token (base64 DerivedQosData). */
int ws_env_take_qos_token(ws_env_t *e, char *out, size_t cap);
/* Render a minimal JSON envelope holding only the fields that were found.
 * Returns bytes written (excluding NUL), or 0 if nothing was captured. */
size_t ws_env_render(const ws_env_t *e, char *out, size_t cap);

#endif /* ORBISRPC_WS_ENV_H */
