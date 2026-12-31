/* discord.h - gateway session + presence (user session token). */
#ifndef DISCORD_H
#define DISCORD_H
#include "ws.h"
#include "jsonlite.h"

/* Discord web client identity defaults (web bundle build 700817). Discord
 * ties a user token to the client/browser/OS that minted it; presenting a
 * different OS or browser from another IP is answered with close 4004.
 * config.json "web_identity" overrides these per user; IDENTIFY, the
 * WebSocket upgrade and REST X-Super-Properties all use the same values.
 * Capabilities 1767421 is what the current web bundle sends; READY may
 * rotate the token and qos_token, which the daemon persists. */
#define DISCORD_GW_CAPABILITIES 1767421u
#define DISCORD_CLIENT_BUILD 700817
#define DISCORD_WEB_UA \
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 " \
    "(KHTML, like Gecko) Chrome/150.0.0.0 Safari/537.36"
#define DISCORD_WEB_BROWSER "Chrome"
#define DISCORD_WEB_OS "Mac OS X"
#define DISCORD_WEB_BROWSER_VERSION "150.0.0.0"
#define DISCORD_WEB_OS_VERSION "10.15.7"
#define DISCORD_WEB_SEC_CH_UA \
    "\"Chromium\";v=\"150\", \"Not_A Brand\";v=\"24\""
#define DISCORD_WEB_LOCALE "en-GB"
#define DISCORD_WEB_TIMEZONE "Europe/London"
#define DISCORD_WEB_ACCEPT_LANGUAGE "en-GB,en;q=0.9"
#define DISCORD_QOS_TOKEN_CAP 3072

typedef struct {
    char browser[32];
    char os[32];
    char browser_version[32];
    char os_version[32];
    char user_agent[256];
    char sec_ch_ua[256];
    char sec_ch_platform[32];
    char locale[32];
    char timezone[64];
    char accept_language[128];
    int client_build;
} discord_web_identity_t;

/* Resolve g_cfg.web_* overrides with legacy defaults (empty config = Mac
 * Chrome web identity; safe for tests and pre-identity configs). */
void discord_identity_resolve(discord_web_identity_t *out);
/* Current client_heartbeat_session_id UUID (rotates every 30 minutes). */
const char *discord_hb_session_id(void);
int64_t discord_hb_session_started_ms(void);

typedef struct {
    ws_t ws;
    char token[512];
    char installation_id[64]; /* persisted per install; generated if absent */
    char qos_token[DISCORD_QOS_TOKEN_CAP]; /* wrapped QosToken sent in IDENTIFY */
    int64_t last_heartbeat;   /* when we last sent op 1 */
    int64_t last_ack;         /* when the gateway last acked (op 11) */
    int64_t hb_interval_ms;
    int seq;                  /* last dispatch sequence (heartbeat payload) */
    int connected;
    int sent_hb;              /* at least one heartbeat sent */
    int64_t presence_sent_at[5];
    unsigned presence_next;
    size_t pending_presence_len;
    char pending_presence[32769];
} discord_t;
/* Returns 0 on READY, -1 network/protocol error, -2 explicit auth rejection
 * (close 4004), -3 invalid session. qos_derived is READY.qos_token (base64
 * DerivedQosData) stored for this token, or NULL. installation_id is the
 * persisted per-install UUID, or NULL to generate an ephemeral one. */
int discord_connect(discord_t *d, const char *token,
                    const char *qos_derived, const char *installation_id);
/* Close-frame classification (pure, host-testable):
 *   -2  close 4004 auth failed -> park until the configured token changes
 *   -4  close 4008 rate limited -> reconnect after a longer backoff
 *   -5  close 4010-4014 invalid shard / sharding / API version / intents
 *       -> permanent config/protocol error, stop retrying
 *   -1  transient / session close -> fresh IDENTIFY with normal backoff */
int discord_close_code_rc(unsigned code);
/* Pure Identify payload builder, exposed for host regression tests.
 * discord_build_identify(token) omits qos_token and generates an
 * installation id; _ex emits qos_token only when non-empty. */
jl_val_t *discord_build_identify(const char *token);
jl_val_t *discord_build_identify_ex(const char *token,
                                    const char *qos_token_wrapped,
                                    const char *installation_id);
/* Web getSuperProperties() object, shared by IDENTIFY and REST
 * X-Super-Properties so both carry the exact same client fingerprint. */
jl_val_t *discord_build_super_properties(void);
/* Wrap READY.qos_token (base64 DerivedQosData) into the base64 QosToken
 * protobuf the official client sends in IDENTIFY. Returns 0 on success. */
int discord_wrap_qos_token(const char *derived_b64, int active,
                           char *out, size_t cap);
/* Per-process client launch UUID (shared with REST super-properties). */
const char *discord_launch_id(void);
/* Last installation id passed to discord_connect ("" before first connect). */
const char *discord_installation_id(void);
void discord_make_uuid(char out[37]);
jl_val_t *discord_build_heartbeat(int seq);
/* Send an op 3 presence update. `details`/`state` are the second/third
 * visible lines (NULL or "" omits each). Artwork: with application_id set,
 * the cover URL (art_url or art_base_url + "<lower titleId>.png") is
 * resolved to an mp: external-asset URL; a failed POST omits the cover
 * rather than sending a dangling key. A bare asset key is sent as-is.
 * Return: 0 sent now; 1 accepted and queued because the gateway rate window
 * is closed (the latest queued state replaces any older pending state and
 * flushes from discord_tick); -1 error. */
int discord_set_presence_ex(discord_t *d, const char *state, const char *name,
                          const char *details,
                          const char *asset_idle, const char *asset_playing,
                         const char *title_id, const char *application_id,
                         const char *art_base_url, const char *art_url,
                         const char *small_art_url,
                         int64_t started_epoch); /* op 3 */
/* Test seam: pure activity-JSON builder (no sockets). token "" skips mp:. */
jl_val_t *discord_build_activity(const char *state, const char *name,
                          const char *details,
                          const char *asset_idle, const char *asset_playing,
                         const char *title_id, const char *application_id,
                         const char *art_base_url, const char *art_url,
                         const char *small_art_url,
                         int64_t started_epoch, const char *token);
int discord_clear_presence(discord_t *d);   /* clear activity, stay online */
/* 0 ok; -1 drop/reconnect; -2 auth-fatal (4004); -3 invalid session
 * (retry promptly); -4 rate limited (4008, long backoff); -5 permanent
 * protocol/config rejection (4010-4014, stop retrying). */
int discord_tick(discord_t *d);
/* Copy and consume a gateway-provided token rotation, if one was observed.
 * Returns 1 when copied, 0 when none is pending, -1 if the output is too small. */
int discord_take_rotated_token(discord_t *d, char *out, size_t cap);
/* Same for READY.qos_token (raw derived block). */
int discord_take_rotated_qos(discord_t *d, char *out, size_t cap);
/* Clear credential copies after a session ends. */
void discord_clear_credentials(discord_t *d);
#endif
