/* stats.h - playtime aggregation from playtime.log into stats.json.
 *
 * The daemon only appends "<title_id> <name> <seconds>" lines (rotated once
 * to playtime.log.1). This module reads both, sums per-title totals, keeps
 * the last session summary, and writes stats.json atomically. Parsing and
 * rendering are pure so the host tests drive them without a console. */
#ifndef ORBISRPC_STATS_H
#define ORBISRPC_STATS_H
#include <stdint.h>
#include <stddef.h>

#define STATS_PATH "/data/orbisRPC/stats.json"
#define STATS_LOG  "/data/orbisRPC/playtime.log"
#define STATS_PREV "/data/orbisRPC/playtime.log.1"
#define STATS_TOPS 16
#define STATS_ID_CAP 16
#define STATS_NAME_CAP 128

typedef struct {
    char id[STATS_ID_CAP];
    char name[STATS_NAME_CAP];
    uint64_t seconds;
    uint64_t sessions;
} stats_title_t;

typedef struct {
    uint64_t total_seconds;
    uint64_t sessions;
    int n_titles;
    stats_title_t titles[STATS_TOPS];
    char last_id[STATS_ID_CAP];
    char last_name[STATS_NAME_CAP];
    uint64_t last_seconds;
    int have_last;
} stats_t;

void stats_init(stats_t *s);
/* Parse one ledger line (no newline required). 0 ok, -1 malformed. */
int stats_parse_line(const char *line, size_t len, char *id, size_t id_cap,
                     char *name, size_t name_cap, uint64_t *seconds);
/* Accumulate one session; keeps the top STATS_TOPS titles by total time. */
void stats_add(stats_t *s, const char *id, const char *name, uint64_t seconds);
/* Parse a whole ledger body (any number of lines). Returns lines accepted. */
int stats_parse_body(stats_t *s, const char *buf, size_t len);
/* Pure JSON render; caller frees. */
char *stats_render_json(const stats_t *s);
/* Read both ledgers and write stats.json atomically. 0 ok, -1 failed. */
int stats_write(const char *path);

#endif
