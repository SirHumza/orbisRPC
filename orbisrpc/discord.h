/* discord.h - gateway session + presence (user session token). */
#ifndef DISCORD_H
#define DISCORD_H
#include "ws.h"
#include "jsonlite.h"

/* Official desktop client IDENTIFY constants (web bundle 0.0.421, build
 * 663810). Capabilities 1734653 (0x1A77FD) includes bit 8; Discord may
 * rotate the user token in READY, and the daemon must persist the
 * replacement. Requesting the same value as the official client while
 * consuming READY.auth_token/qos_token keeps the session consistent. */
#define DISCORD_GW_CAPABILITIES 1734653u
#define DISCORD_CLIENT_VERSION "0.0.421"
#define DISCORD_CLIENT_BUILD 663810
#define DISCORD_ELECTRON_VERSION "37.6.0"
#define DISCORD_USER_AGENT \
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 " \
    "(KHTML, like Gecko) discord/0.0.421 Chrome/138.0.7204.251 " \
    "Electron/37.6.0 Safari/537.36"
#define DISCORD_QOS_TOKEN_CAP 3072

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
