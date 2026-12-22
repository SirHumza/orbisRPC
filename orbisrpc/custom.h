/* custom.h - community-contributed title metadata, for apps nothing else knows.
 *
 * config/custom.json entries are
 *   {"id":"CUSA...","name":"...","cover":"https://...",
 *    "details":"optional line", "state":"optional state", "template":"..."}
 * The optional fields are per-game presence overrides; ids without them
 * behave exactly like the original name/cover entries.
 */
#ifndef ORBISRPC_CUSTOM_H
#define ORBISRPC_CUSTOM_H

#include <stddef.h>

#define CUSTOM_MAX_NAME 176   /* matches retro: long titles are not truncated */
#define CUSTOM_MAX_URL  320   /* matches retro: cover URLs can be long */
#define CUSTOM_MAX_DETAILS 128
#define CUSTOM_MAX_STATE 128
#define CUSTOM_MAX_TEMPLATE 128

typedef struct {
    char id[16];
    char name[CUSTOM_MAX_NAME];
    char cover[CUSTOM_MAX_URL];
    char details[CUSTOM_MAX_DETAILS];   /* presence details override */
    char state[CUSTOM_MAX_STATE];       /* presence state override */
    char tmpl[CUSTOM_MAX_TEMPLATE];     /* details template override */
} custom_entry_t;

/* Clear all fields. */
void custom_entry_clear(custom_entry_t *e);

/* Resolve a TITLEID against the community list (name/cover only).
 *
 * Writes the display name and, when the entry carries one, a cover URL.
 * Returns 0 on a hit, -1 on a miss or any fetch failure. Never fatal: every
 * failure path leaves the caller's buffers empty so the raw title id is used. */
int custom_resolve(const char *title_id, char *name, size_t name_cap,
                   char *url, size_t url_cap);

/* Full lookup including optional presence overrides. Results (including a
 * miss) are memoised in RAM; the on-disk list cache is scanned while fresh
 * and fetches back off after a failure. Returns 0 on a hit, -1 on a miss. */
int custom_lookup(const char *title_id, custom_entry_t *out);

/* Non-blocking variant: checks only the RAM memo and the fresh on-disk
 * cache (never touches the network). Used on the daemon presence path so a
 * display override can never stall heartbeats. Returns 0 on a hit. */
int custom_lookup_local(const char *title_id, custom_entry_t *out);

/* Fetch/refresh the on-disk custom list once if missing or stale. Bounded
 * by the same deadline/backoff as normal lookups; best-effort. */
void custom_prefetch(void);

/* Pull the entry for `pat` ("id":"XXXX") out of a body region. Pure, so the
 * host tests can drive it without a socket. The region need not be NUL
 * terminated; complete objects support JSON whitespace and field reordering.
 * Returns 1 when a usable name was recovered, 0 otherwise. Both buffers are
 * cleared first: on a miss the caller must not be left holding the previous
 * title's name. */
int custom_extract(const char *p, size_t len, const char *pat,
                   char *name, size_t name_cap,
                   char *url, size_t url_cap);

/* Full pure extractor (name, cover and optional override fields). */
int custom_extract_full(const char *p, size_t len, const char *pat,
                        custom_entry_t *out);

#endif /* ORBISRPC_CUSTOM_H */
