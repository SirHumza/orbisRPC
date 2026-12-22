/* status.h - local daemon status receipt (/data/orbisRPC/status.json).
 *
 * Written atomically (tmp + fsync + rename, 0600). Never contains the token
 * or any credential; token_hash is a short non-reversible fingerprint so a
 * user can see which saved token is active without exposing it. */
#ifndef ORBISRPC_STATUS_H
#define ORBISRPC_STATUS_H
#include <stdint.h>
#include <stddef.h>

#define STATUS_PATH "/data/orbisRPC/status.json"
#define STATUS_TITLE_CAP 16
#define STATUS_NAME_CAP 128
#define STATUS_BUILD_CAP 32
#define STATUS_UPDATE_CAP 64
#define STATUS_ERROR_CAP 128
#define STATUS_HASH_CAP 17

typedef struct {
    char build[STATUS_BUILD_CAP];
    int connected;
    int token_rejected;       /* gateway close 4004 currently parked */
    int auto_update;
    int auto_update_install;
    uint64_t posts;
    uint64_t reconnects;
    int failed_connects;
    int64_t uptime_s;
    char current_title[STATUS_TITLE_CAP];
    char current_name[STATUS_NAME_CAP];
    int64_t session_started;
    char token_hash[STATUS_HASH_CAP]; /* 16-hex FNV-1a prefix, never the token */
    char update_state[STATUS_UPDATE_CAP];
    char last_error[STATUS_ERROR_CAP];
} status_info_t;

/* Pure JSON serialization; caller frees. */
char *status_render_json(const status_info_t *st);
/* Atomic owner-only write. Returns 0 on success, -1 on failure. */
int status_write(const char *path, const status_info_t *st);

#endif
