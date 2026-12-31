/* gwstate.h - persistent gateway client state.
 *
 * Stored separately from the user's config.json so READY rotation handling
 * never rewrites user settings:
 *   installation_id  persisted per-install UUID sent in IDENTIFY/REST
 *   qos_token        last READY.qos_token (base64 DerivedQosData), bound to
 *                    the token hash it was issued for; echoed in the next
 *                    IDENTIFY only when the live token still matches
 *   token_hash       FNV-1a 64-bit hash of the token qos_token belongs to
 */
#ifndef GWSTATE_H
#define GWSTATE_H
#include <stdint.h>
#include <stddef.h>
#include "ws_env.h"

#define GW_STATE_PATH "/data/orbisRPC/gateway.json"

typedef struct {
    char installation_id[64];
    char qos_token[WS_ENV_QOS_TOKEN_CAP];
    uint64_t token_hash;
} gw_state_t;

uint64_t gw_token_hash(const char *token);
void gw_state_defaults(gw_state_t *s);
/* 0 loaded, -1 missing/unreadable/invalid (s keeps defaults). */
int gw_state_load(const char *path, gw_state_t *s);
/* Atomic tmp + fsync + rename. 0 saved, -1 failed. */
int gw_state_save(const char *path, const gw_state_t *s);
/* Generate installation_id when missing/malformed. Returns 1 if generated. */
int gw_state_ensure_installation(gw_state_t *s);
/* READY.qos_token to echo for this token, or NULL when absent/stale. */
const char *gw_state_qos_for_token(const gw_state_t *s, const char *token);

#endif /* GWSTATE_H */
