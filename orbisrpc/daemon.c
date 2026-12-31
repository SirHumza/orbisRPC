/* daemon.c - orbisRPC core loop (payload ELF only).
 *
 * Auth model: a Discord USER SESSION token pasted into config.json ("token").
 * There is no OAuth flow anymore — OAuth2 access tokens are rejected by the
 * gateway (close 4004), which was why v1 never worked.
 *
 * A `stop` flag is polled so a signal handler can shut the loop down cleanly. */
#include "cfg.h"
#include "auth_rotation.h"
#include "daemon.h"
#include "clock.h"
#include "lock.h"
#include "timesync.h"
#include "health.h"
#include "log.h"
#include "fsutil.h"
#include "ws.h"
#include "discord.h"
#include "detect.h"
#include "fw.h"
#include "notify.h"
#include "updater.h"
#include "version.h"
#include "jsonlite.h"
#include "art.h"
#include "template.h"
#include "gwstate.h"
#include "custom.h"
#include "status.h"
#include "stats.h"
#include <sys/stat.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <unistd.h>
#include <string.h>
#include <time.h>

extern cfg_t g_cfg;

static volatile sig_atomic_t s_stop = 0;

/* Session/detection state, hoisted to file scope. These were function
 * statics inside daemon_run, which meant a supervisor retry — a second
 * daemon_run call after a fault — inherited the faulted run's leftovers.
 * daemon_sess_reset() (supervise.c) clears them at every daemon_run
 * entry. */
static daemon_sess_t s_sess;

/* The live connection, so the crash hook can close it from normal
 * context. File scope (not a daemon_run local): after a fault the old
 * frame is gone, and the hook must never read an unwound stack. */
static discord_t s_dc;
/* Gate for the hook: 1 only while s_dc is a provably zeroed, fully
 * constructed connection. Makes the hook one-shot and refusable — a
 * second fault inside the hook must not recurse. */
static volatile sig_atomic_t s_dc_armed = 0;

int daemon_crash_cleanup(void){
    /* The pid lock is released unconditionally and first: it is held
     * from before the connection exists, so even a pre-arm fault must
     * not leave the retry standing down against its own stale lock. */
    lock_release();
    if(!s_dc_armed) return 1;   /* nothing else provably exists yet */
    s_dc_armed = 0;             /* one-shot: never touch s_dc twice */
    if(daemon_stop_requested()) return 0;  /* stop asked mid-fault */
    if(s_dc.connected) discord_clear_presence(&s_dc);
    ws_close(&s_dc.ws);
    return 1;
}

/* Tells a running daemon_run() to shut down. */
void daemon_request_stop(void){ s_stop = 1; }
void daemon_clear_stop(void){ s_stop = 0; }
int daemon_stop_requested(void){ return s_stop; }

/* SIGTERM/SIGINT (payload managers, kill): set the flag only — the loops
 * unwind through their normal cleanup (presence clear, session save,
 * socket close) instead of dying mid-write. */
static void daemon_on_signal(int sig){
    (void)sig;
    s_stop = 1;
}

/* sigaction with SA_RESTART instead of signal(): signal() has
 * implementation-defined semantics (handler reset, interrupted syscalls),
 * sigaction pins ours — flag store only, syscalls resume. */
static void daemon_arm_signal(int sig){
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = daemon_on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(sig, &sa, NULL);
}

/* Sleep up to `secs` but wake within a second when stop is requested,
 * so we never hang on a long backoff. Returns 1 stopped. */
static int sleep_stop(int secs){
    for(int i = 0; i < secs; i++){
        if(s_stop) return 1;
        lock_heartbeat();
        if(!lock_is_held()){
            log_msg("WARN: single-instance lock was lost; stopping to avoid a duplicate daemon");
            s_stop = 1;
            return 1;
        }
        sleep(1);
    }
    return s_stop;
}

/* Last known Settings-screen state: 1 in Settings, 0 elsewhere, -1 never
 * determined. Settings overlays a running game without closing it, so while it
 * is up the presence is REPLACED by a dedicated "In Settings" one rather than
 * the game carrying a changed state line. -1 is sticky: an unknown probe
 * result must not overwrite a real reading. */
static int s_in_settings = -1;
/* 1 once the Settings presence is on the wire, so a poll storm does not
 * re-post it; cleared when Settings closes so returning re-posts the game. */
static int s_settings_posted = 0;
/* Same for the web browser. */
static int s_in_browser = -1;
static int s_browser_posted = 0;
/* A rotated token accepted in memory but not yet saved (retried each tick). */
static char s_pending_rotated[512];
/* Persistent gateway client state (installation id + QoS token). */
static gw_state_t s_gw;
static int s_gw_loaded = 0;
static int s_gw_dirty = 0;

/* Shown when the gateway closes with 4004 (token rejected). */
#define TOKEN_REJECTED_MSG "Discord token invalid or expired - paste a fresh token in config.json"

/* Status receipt + health counters shared with status_flush(). Kept at file
 * scope so every transition (connect, presence, reconcile, 4004) can refresh
 * status.json without threading a dozen locals through each branch. */
static int64_t g_boot_mono = 0;
static unsigned n_posts = 0, n_reconnects = 0;
static int conn_fails = 0;
static int g_connected = 0;
static int g_token_rejected = 0;
static char g_update_state[STATUS_UPDATE_CAP] = "";
static char g_last_error[STATUS_ERROR_CAP] = "";
static int64_t g_status_written = 0;

/* Non-reversible fingerprint for status.json: never the token itself. */
static void status_hash_token(const char *tok, char *out, size_t cap){
    uint64_t h = 1469598103934665603ULL;
    for(const unsigned char *p = (const unsigned char *)(tok ? tok : ""); *p; p++){
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    snprintf(out, cap, "%016llx", (unsigned long long)h);
}

static void status_flush(int force){
    int64_t now = orbis_mono_s();
    if(!force && g_status_written && now - g_status_written < 30) return;
    g_status_written = now;
    status_info_t st;
    memset(&st, 0, sizeof st);
    snprintf(st.build, sizeof st.build, "%s", ORBISRPC_VERSION);
    st.connected = g_connected;
    st.token_rejected = g_token_rejected;
    st.auto_update = g_cfg.auto_update;
    st.auto_update_install = g_cfg.auto_update_install;
    st.posts = n_posts;
    st.reconnects = n_reconnects;
    st.failed_connects = conn_fails;
    st.uptime_s = g_boot_mono > 0 ? now - g_boot_mono : 0;
    if(st.uptime_s < 0) st.uptime_s = 0;
    if(s_sess.active && s_sess.last[0]){
        snprintf(st.current_title, sizeof st.current_title, "%s", s_sess.sess_tid);
        snprintf(st.current_name, sizeof st.current_name, "%s", s_sess.last);
        st.session_started = s_sess.started;
    }
    status_hash_token(g_cfg.token, st.token_hash, sizeof st.token_hash);
    snprintf(st.update_state, sizeof st.update_state, "%s", g_update_state);
    snprintf(st.last_error, sizeof st.last_error, "%s", g_last_error);
    if(status_write(STATUS_PATH, &st) != 0)
        log_dbg("status: write failed");
}

/* Read the console firmware once per presence build. */
static void current_fw(char *out, size_t cap){
    if(!out || cap == 0) return;
    snprintf(out, cap, "unknown");
    fw_version(out, cap);
}

static void expand_presence(char *out, size_t cap, const char *tmpl,
                            const char *name, const char *title_id,
                            const char *fw){
    template_vars_t v = {
        name ? name : "",
        title_id ? title_id : "",
        fw ? fw : "",
        ORBISRPC_VERSION,
        "PlayStation 4"
    };
    template_expand(tmpl, &v, out, cap);
}

/* State line for games/Settings/home: custom template if configured,
 * otherwise "Firmware X.YY" when show_firmware is on. Empty = omit. */
static void firmware_state_line(char *out, size_t cap,
                                const char *name, const char *title_id){
    if(!out || cap == 0) return;
    out[0] = 0;
    if(!g_cfg.show_firmware) return;
    char fw[16];
    current_fw(fw, sizeof fw);
    if(g_cfg.presence_state_game[0]){
        expand_presence(out, cap, g_cfg.presence_state_game, name, title_id, fw);
        return;
    }
    snprintf(out, cap, "Firmware %s", fw);
}

/* The second visible line, per context. All operator strings go through
 * %token% expansion; default output is unchanged. */
static void details_for_home(char *out, size_t cap){
    char fw[16];
    current_fw(fw, sizeof fw);
    const char *tmpl = g_cfg.presence_details_home[0]
        ? g_cfg.presence_details_home : "Idling on Home Menu";
    expand_presence(out, cap, tmpl, "PlayStation 4", "home", fw);
}
static void details_for_game(const char *title_id, const char *name,
                             char *out, size_t cap){
    if(!out || cap == 0) return;
    out[0] = 0;
    char fw[16];
    current_fw(fw, sizeof fw);
    const char *tmpl = "";
    /* Media apps get their own phrasing: Discord draws a "Watching" context
     * of its own for type 3, so this line says where, not what. */
    if(title_id && title_id[0] && detect_media_type(title_id) == 3)
        tmpl = "Watching on PlayStation 4";
    /* presence_state is legacy ("On PS4"). If the operator has changed it from
     * that default it wins, so an existing customisation is not silently lost
     * now that presence_details_game exists. */
    else if(g_cfg.presence_state[0] && strcmp(g_cfg.presence_state, "On PS4") != 0)
        tmpl = g_cfg.presence_state;
    /* The old default "Playing %name%" duplicated the bold game title and
     * is not part of official PSN presence; treat it as unset. */
    else if(g_cfg.presence_details_game[0] &&
            strcmp(g_cfg.presence_details_game, "Playing %name%") != 0)
        tmpl = g_cfg.presence_details_game;
    if(!tmpl[0]) return;
    expand_presence(out, cap, tmpl, name, title_id, fw);
}
static void details_for_settings(char *out, size_t cap){
    char fw[16];
    current_fw(fw, sizeof fw);
    const char *tmpl = g_cfg.presence_settings_text[0]
        ? g_cfg.presence_settings_text : "In Settings";
    expand_presence(out, cap, tmpl, "PlayStation 4", "settings", fw);
}

/* Effective artwork URLs, most specific first.
 * large: large_art -> home_art. small: small_art -> large.
 * Returns NULL when nothing is configured, which makes discord.c
 * omit the assets rather than send a dangling key. */
static const char *large_art_url(void){
    if(g_cfg.large_art[0]) return g_cfg.large_art;
    if(g_cfg.home_art[0])   return g_cfg.home_art;
    return NULL;
}
static const char *small_art_url(void){
    if(g_cfg.small_art[0]) return g_cfg.small_art;
    return large_art_url();
}

/* Browser image: its own key, falling back to the idle logo so a console
 * without a browser.png still renders something sensible. */
static const char *browser_art_url(void){
    if(g_cfg.browser_art[0]) return g_cfg.browser_art;
    return large_art_url();
}

static int have_token(const cfg_t *c){
    if(!c || !c->token[0]) return 0;
    if(strcmp(c->token,"SET_ME")==0) return 0;
    /* reject whitespace-only / trivially short tokens */
    size_t n = strlen(c->token);
    if(n < 16) return 0;
    for(size_t i = 0; i < n; i++){
        if(c->token[i]!=' ' && c->token[i]!='\t' && c->token[i]!='\r' && c->token[i]!='\n')
            return 1;
    }
    return 0;
}

static void gw_state_init_once(void){
    if(s_gw_loaded) return;
    s_gw_loaded = 1;
    gw_state_defaults(&s_gw);
    if(gw_state_load(GW_STATE_PATH, &s_gw) != 0)
        log_msg("gateway state: starting fresh");
    if(gw_state_ensure_installation(&s_gw)){
        if(gw_state_save(GW_STATE_PATH, &s_gw) == 0)
            log_msg("gateway state: installation id created");
        else
            log_msg("WARN: gateway state save failed; installation id is session-only");
    }
}

/* Persist credentials the gateway handed back in READY:
 *  - auth_token rotation -> config.json (lineage-checked; manual edits win)
 *  - qos_token           -> gateway.json, bound to the live token hash
 * Called right after connect (READY fully drained) and every tick as a retry.
 * Never logs token values. */
static void persist_gateway_credentials(void){
    char rotated[512] = {0};
    int have_rot = 0;
    int rot_retry = s_pending_rotated[0] != 0;
    if(rot_retry){
        strncpy(rotated, s_pending_rotated, sizeof rotated - 1);
        have_rot = 1;
    } else {
        int got = discord_take_rotated_token(&s_dc, rotated, sizeof rotated);
        if(got < 0)
            log_msg("WARN: gateway supplied an unusable rotated token; keeping current config");
        else if(got == 1 && strcmp(rotated, s_dc.token) != 0)
            have_rot = 1;
    }

    char qos[WS_ENV_QOS_TOKEN_CAP] = {0};
    char qos_owner[512] = {0};
    int have_qos = 0;
    int got_qos = discord_take_rotated_qos(&s_dc, qos, sizeof qos);
    if(got_qos < 0)
        log_msg("WARN: gateway supplied an unusable QoS token; ignoring");
    else if(got_qos == 1 && qos[0]){
        strncpy(qos_owner, have_rot ? rotated : s_dc.token,
                sizeof qos_owner - 1);
        have_qos = 1;
    }

    int manual_override = 0;
    if(have_rot){
        cfg_t disk = g_cfg;
        int lk = cfg_lock(CFG_PATH);
        int loaded = (cfg_load(CFG_PATH, &disk) == 0);
        if(loaded && !rot_retry && disk.token[0] &&
           strcmp(disk.token, s_dc.token) != 0){
            /* Manual config edit during the session wins. */
            log_msg("config token changed during session; keeping manual value");
            s_pending_rotated[0] = 0;
            have_rot = 0;
            manual_override = 1;
        } else {
            if(!loaded) disk = g_cfg;
            strncpy(disk.token, rotated, sizeof disk.token - 1);
            disk.token[sizeof disk.token - 1] = 0;
            if(cfg_save(CFG_PATH, &disk) == 0){
                g_cfg = disk;
                s_pending_rotated[0] = 0;
                log_msg("Discord token rotation saved");
            } else {
                strncpy(s_pending_rotated, rotated,
                        sizeof s_pending_rotated - 1);
                s_pending_rotated[sizeof s_pending_rotated - 1] = 0;
                strncpy(g_cfg.token, rotated, sizeof g_cfg.token - 1);
                g_cfg.token[sizeof g_cfg.token - 1] = 0;
                log_msg("WARN: rotated token active in memory; config save failed (will retry)");
            }
            strncpy(s_dc.token, rotated, sizeof s_dc.token - 1);
            s_dc.token[sizeof s_dc.token - 1] = 0;
        }
        if(lk >= 0) cfg_unlock(lk);
    }

    const char *live = s_dc.token;
    uint64_t live_hash = gw_token_hash(live);
    int changed = 0;

    if(have_rot || manual_override){
        /* A new token invalidates the old signed QoS block. */
        if(s_gw.qos_token[0] || s_gw.token_hash != live_hash){
            memset(s_gw.qos_token, 0, sizeof s_gw.qos_token);
            s_gw.token_hash = live_hash;
            changed = 1;
        }
    }

    if(have_qos){
        if(strcmp(qos_owner, live) != 0){
            log_msg("ignoring stale QoS token (bound to a different token)");
        } else if(strcmp(s_gw.qos_token, qos) != 0 ||
                  s_gw.token_hash != live_hash){
            strncpy(s_gw.qos_token, qos, sizeof s_gw.qos_token - 1);
            s_gw.qos_token[sizeof s_gw.qos_token - 1] = 0;
            s_gw.token_hash = live_hash;
            changed = 1;
            log_msg("Discord QoS token updated");
        }
    }

    if(!changed && !s_gw_dirty && s_gw.qos_token[0] &&
       s_gw.token_hash != live_hash){
        /* Config token edited by hand: drop QoS bound to the old token. */
        memset(s_gw.qos_token, 0, sizeof s_gw.qos_token);
        s_gw.token_hash = live_hash;
        changed = 1;
    }

    if(changed) s_gw_dirty = 1;
    if(s_gw_dirty){
        if(gw_state_save(GW_STATE_PATH, &s_gw) == 0){
            s_gw_dirty = 0;
        } else {
            log_msg("WARN: gateway state save failed; keeping in memory (will retry)");
        }
    }
    memset(rotated, 0, sizeof rotated);
    memset(qos, 0, sizeof qos);
}

/* Persist the live session (atomic tmp+rename). Called on every
 * transition and on clear so a restart resumes instead of resetting. */
static void sess_save(const char *tid, const char *name, int64_t started){    jl_val_t *r = jl_new_object();
    if(!r) return;
    jl_obj_set(r, "title_id", jl_new_string(tid ? tid : ""));
    jl_obj_set(r, "name", jl_new_string(name ? name : ""));
    jl_obj_set(r, "started", jl_new_number((double)started));
    jl_obj_set(r, "saved_at", jl_new_number((double)time(NULL)));
    char *s = jl_stringify(r);
    jl_free(r);
    if(!s) return;
    FILE *f = fopen("/data/orbisRPC/session.json.new", "wb");
    if(f){
        int ok = (fputs(s, f) >= 0) && (fflush(f) == 0);
        if(fclose(f) != 0) ok = 0;
        /* force bytes to disk before rename (same as cfg_save) */
        if(ok && orbis_fsync_path("/data/orbisRPC/session.json.new") != 0) ok = 0;
        if(ok && rename("/data/orbisRPC/session.json.new",
                        "/data/orbisRPC/session.json") != 0){
            log_msg("session save failed; will retry on next transition");
            ok = 0;
        }
        if(!ok) remove("/data/orbisRPC/session.json.new");
    }
    free(s);
}

/* Playtime ledger: append-only "<title_id> <name> <seconds>" per finished
 * session. Totals are computed by readers (app/docs); the daemon only
 * appends, so a corrupt ledger can never break the runtime. Bounded by
 * one rotation generation: ~40 bytes per line means 64KB is years of
 * sessions, and readers that want full history sum both files. */
#define LEDGER_CAP (64*1024)
#define LEDGER_PATH "/data/orbisRPC/playtime.log"
#define LEDGER_PREV "/data/orbisRPC/playtime.log.1"
static void ledger_append(const char *tid, const char *name,
                          int64_t started, int64_t ended){
    if(!tid || !tid[0] || ended <= started || started <= 0) return;
    struct stat st;
    if(stat(LEDGER_PATH, &st) == 0 && (uint64_t)st.st_size > LEDGER_CAP){
        remove(LEDGER_PREV);
        rename(LEDGER_PATH, LEDGER_PREV);
    }
    FILE *f = fopen(LEDGER_PATH, "ab");
    if(!f) return;
    fprintf(f, "%s %s %lld\n", tid, (name && name[0]) ? name : "?",
            (long long)(ended - started));
    fclose(f);
    /* Refresh stats.json from both ledger generations (bounded 64KB x2). */
    (void)stats_write(STATS_PATH);
}

/* Deterministic jitter ±20% without RNG state: hash of mono time and a
 * counter. Keeps reconnect storms decorrelated across restarts. */
static int backoff_jitter(int base, unsigned *ctr){
    unsigned x = (unsigned)orbis_mono_s() * 2654435761u + (++(*ctr)) * 40503u;
    x ^= x >> 15; x *= 0x2c1b3c6du; x ^= x >> 12;
    int pct = 80 + (int)(x % 41); /* 80..120 */
    return (base * pct) / 100;
}

/* Next reconnect delay: exponential from base, cap 60s for the first 10
 * consecutive failures, then 10-minute cadence (quiet persistence, never
 * exit). Returns the delay; bumps *fails. */
static int reconnect_delay(int *fails, int base, unsigned *jctr){
    int n = ++(*fails);
    int b = base;
    for(int i = 1; i < n && b < 60; i++) b *= 2;
    if(b > 60) b = 60;
    /* Quiet persistence, but never a 10-minute blackout: a console that
     * regains Wi-Fi should be back on Discord within two minutes. */
    if(n > 10) b = 120;
    return backoff_jitter(b, jctr);
}

/* Explicit presence state (logged on every transition; no ambiguous
 * states): NONE -> HOME <-> GAME, with reconnects re-posting. */
/* pres_state_t lives in daemon.h (session struct needs it). */
static const char *pres_name(pres_state_t s){
    return s == PS_GAME ? "GAME" : s == PS_HOME ? "HOME" : "NONE";
}
static void pres_set(pres_state_t *cur, pres_state_t next){
    if(*cur == next) return;
    log_msg("STATE: presence %s -> %s", pres_name(*cur), pres_name(next));
    *cur = next;
}
/* Returns 0 normal stop, 1 config error, 2 auth-fatal (bad token). */
int daemon_run(void){
    /* A supervisor retry enters here again after a fault: start from a
     * clean session state instead of the faulted run's leftovers.
     * s_stop is deliberately NOT cleared: a stop requested while the
     * supervisor was backing off must stick. */
    daemon_sess_reset(&s_sess);
    g_boot_mono = orbis_mono_s();
    n_posts = 0; n_reconnects = 0; conn_fails = 0;
    g_connected = 0; g_token_rejected = 0;
    g_update_state[0] = 0; g_last_error[0] = 0;
    g_status_written = 0;
    s_in_settings = s_in_browser = -1;
    s_settings_posted = s_browser_posted = 0;
    memset(&s_dc, 0, sizeof s_dc);
    s_dc_armed = 1;
#ifdef SIGPIPE
    /* A peer RST during TLS/DNS writes must return EPIPE, not kill the daemon. */
    signal(SIGPIPE, SIG_IGN);
#endif
#ifdef SIGTERM
    daemon_arm_signal(SIGTERM);
#endif
#ifdef SIGINT
    daemon_arm_signal(SIGINT);
#endif
    {
        /* /data can be a moment late on early boot / immediate re-injection.
         * Wait a bounded time instead of dying on the first mkdir failure. */
        int ready = 0;
        for(int waited = 0; waited <= 20; waited++){
            if(mkdir(DATA_DIR, 0777) == 0){ ready = 1; break; }
            struct stat st;
            if(stat(DATA_DIR, &st) == 0 && S_ISDIR(st.st_mode)){ ready = 1; break; }
            if(waited == 0){
                log_init(LOG_PATH);
                log_msg("waiting for %s to become writable (errno=%d)", DATA_DIR, errno);
            }
            if(s_stop || waited == 20) break;
            sleep(1);
        }
        if(!ready){
            log_init(LOG_PATH);
            log_msg("FATAL: cannot create %s; check /data writable", DATA_DIR);
            log_close();
            return 1;
        }
    }
    log_init(LOG_PATH);
    log_msg("orbisRPC daemon start — build %s %s", __DATE__, __TIME__);
    /* Single writer: a second launch (or a stale pileup from repeated
     * injections) stands down instead of fighting over the gateway. */
    {
        int lr = lock_acquire();
        for(int waited = 0; lr == 1 && waited < 5 && !s_stop; waited++){
            if(waited == 0)
                log_msg("another daemon holds the lock; waiting briefly for it to exit");
            sleep(1);
            lr = lock_acquire();
        }
        if(lr == 1){
            log_msg("another daemon holds the lock; standing down");
            notify_once_boot("already", "orbisRPC is already running");
            log_close();
            return 0;
        }
        if(lr != 0) log_msg("WARN: lock error; continuing without guard");
        else notify_once_boot("boot", "orbisRPC loaded");
    }
    /* Crash recovery: unclean-boot marker + consecutive-failure counter.
     * Only boots that die before going healthy count; normal reboots and
     * token-less idles never trip safe mode. */
    int safe_mode = health_boot_note_crash();
    if(safe_mode)
        log_msg("WARN: repeated unclean boots; safe mode (updates off)");
    cfg_defaults(&g_cfg);
    {
        /* Reading config must NEVER depend on the advisory lock: some
         * filesystems/kernels reject fcntl locks, and gating reads on it left
         * the daemon stuck on defaults ("no token") on those consoles. */
        int config_lock = cfg_lock(CFG_PATH);
        if(config_lock < 0)
            log_msg("WARN: config lock unavailable; reading/writing without it");
        int load_rc = cfg_load(CFG_PATH, &g_cfg);
        if(load_rc != 0){
            /* First boot: drop a template so FTP edit is the only step */
            FILE *probe = fopen(CFG_PATH, "rb");
            if(!probe){
                cfg_defaults(&g_cfg);
                if(cfg_save(CFG_PATH, &g_cfg) != 0)
                    log_msg("WARN: template config unwritable; token edits will not persist");
                else
                    log_msg("created template %s; edit \"token\" then reboot", CFG_PATH);
            } else fclose(probe);
            log_msg("config load failed; running on defaults until valid config appears");
            notify_once_boot("cfgfail", "config.json unreadable - using defaults");
        }
        if(config_lock >= 0) cfg_unlock(config_lock);
    }
    if(!g_cfg.enabled){ log_msg("disabled in config; exiting"); lock_release(); health_mark_clean(); log_close(); return 0; }
    log_set_debug(g_cfg.debug);
    if(g_cfg.debug) log_dbg("debug logging on (config)");
    gw_state_init_once();
    /* Boot census. MUST come after cfg_load(): an earlier revision printed this
     * before the load and so reported the zero-initialised global, which made a
     * correctly enabled pkgzone_enabled read as "off". */
    {
        char fw[16] = "unknown";
        fw_version(fw, sizeof fw);
        int st = detect_settings_active();
        log_msg("env: firmware=%s pkgzone=%s settings_probe=%s debug=%d",
                fw, g_cfg.pkgzone_enabled ? "on" : "off",
                st == 1 ? "in-settings" : (st == 0 ? "ok" : "unavailable"),
                g_cfg.debug);
    }
    /* Wall-clock correction for Discord timestamps (PSN time sync is
     * typically blocked on jailbroken consoles). Boot sweep is bounded;
     * hourly ticks are single-host attempts (never stall heartbeats).
     * A fresh sync also steps the system clock itself so TLS cert
     * verification never fails after an RTC loss. */
    if(time_sync_all() == 0){
        time_apply_offset();
        /* A clock step makes the lock mtime look old; refresh it right away
         * so a concurrent launch never mistakes this live daemon for stale. */
        lock_heartbeat();
    }
    if(!have_token(&g_cfg)){
        /* Waiting for configuration is a HEALTHY boot, not a crash:
         * mark clean so token-less boots never trip safe mode. */
        health_mark_healthy();
        log_msg("FATAL: put your Discord user token in %s as \"token\":\"...\"", CFG_PATH);
        notify_once_boot("notoken", "No Discord token - edit config.json");
        lock_release();
        log_close();
        return 1;
    }

    /* Update check once per boot, before first connect. Never fatal.
     * auto_update_install=1 downloads + verifies the allowlisted ELF asset
     * (size, ELF header, release sha256 digest), backs up both payloads and
     * atomically replaces them, then exits for a clean relaunch. With
     * auto_update_install=0 this stays check-only and just notifies. */
    if(g_cfg.auto_update && !safe_mode){
        char newer[32] = "";
        if(g_cfg.auto_update_install){
            char uerr[64] = "";
            int ur = updater_check_install(newer, sizeof newer, uerr, sizeof uerr);
            if(ur > 0){
                snprintf(g_update_state, sizeof g_update_state,
                         "installed %s", newer);
                char msg[96];
                snprintf(msg, sizeof msg, "Updated to %s - restarting", newer);
                notify_once_boot("update", msg);
                log_msg("updater: installed %s (local %s); restarting payload",
                        newer, ORBISRPC_VERSION);
                status_flush(1);
                lock_release();
                memset(g_cfg.token, 0, sizeof g_cfg.token);
                gw_state_defaults(&s_gw);
                s_gw_loaded = 0;
                health_mark_clean();
                log_close();
                return 2;
            } else if(ur < 0){
                snprintf(g_update_state, sizeof g_update_state,
                         "failed: %s", uerr[0] ? uerr : "unknown");
                log_msg("updater: install skipped/failed (%s)", uerr);
            } else {
                snprintf(g_update_state, sizeof g_update_state, "current");
                log_msg("updater: already current (local %s)", ORBISRPC_VERSION);
            }
        } else {
            int ur = updater_check_notify(newer, sizeof newer);
            if(ur > 0){
                snprintf(g_update_state, sizeof g_update_state,
                         "available %s", newer);
                char msg[96];
                snprintf(msg, sizeof msg,
                         "Update %s available - download the new ELF", newer);
                notify_once_boot("update", msg);
                log_msg("updater: notification sent for %s (local %s)",
                        newer, ORBISRPC_VERSION);
            } else {
                snprintf(g_update_state, sizeof g_update_state, "%s",
                         ur == 0 ? "current" : "check failed");
                log_msg("updater: %s (local %s)",
                        ur == 0 ? "already current" : "check failed",
                        ORBISRPC_VERSION);
            }
        }
    } else if(safe_mode){
        log_msg("updater: skipped (safe mode)");
        snprintf(g_update_state, sizeof g_update_state, "skipped (safe mode)");
    }
    /* Refresh the community custom list once per boot (local cache is 24h
     * fresh; this only fetches when missing/stale). Presence overrides are
     * looked up locally so a network stall can never delay heartbeats. */
    custom_prefetch();
    lock_heartbeat();
    /* Stats ledger summary is refreshed at boot and after every session. */
    (void)stats_write(STATS_PATH);
    status_flush(1);

    int base_poll = g_cfg.poll_interval_s;
    if(base_poll < 5) base_poll = 5;
    if(base_poll > 60) base_poll = 60;
    /* Reconnect policy: exponential backoff with deterministic jitter,
     * cap 60s for the first 10 consecutive failures, then 10-minute
     * cadence (quiet persistence, never exit). Success resets. */
    int backoff = base_poll;
    char rejected_token[sizeof g_cfg.token] = {0};
    unsigned jctr = 0;
    /* "Connected to Discord" policy: once on the first successful connect,
     * then only again if a connect attempt actually failed in between.
     *
     * Deliberately NOT counting mid-session drops. The gateway can drop and
     * come straight back (heartbeat ACKs, a brief outage) and treating that
     * as a failure would re-notify on every cycle, which is the spam this
     * replaces. Only a failed connect attempt -- rc != 0 from
     * discord_connect -- counts as "we could not reach Discord". */
    int announced_connected = 0;
    int connect_failed_since_ok = 0;
    /* Health metrics (hourly HEALTH line). Counters live at file scope so
     * status_flush() reports them too. */
    int64_t boot_mono = g_boot_mono;
    int64_t last_health = 0;
    int exit_code = 0, gw_fatal = 0;
    for(;;){ /* outer: connect cycles with backoff
     * (gw_fatal breaks out after a permanent gateway rejection) */
        if(gw_fatal){ exit_code = 1; break; }
        if(s_stop) break;
        /* re-read config every cycle so token edits land without a reboot.
         * On parse failure keep s_sess.last-good config instead of stale defaults. */
        {
            lock_heartbeat();
            if(!lock_is_held()){
                log_msg("WARN: single-instance lock was lost; stopping to avoid a duplicate daemon");
                s_stop = 1;
                break;
            }
            cfg_t next = g_cfg;
            int config_lock = cfg_lock(CFG_PATH);
            if(cfg_load(CFG_PATH, &next) == 0){
                if(next.debug != g_cfg.debug)
                    log_msg("debug logging %s", next.debug ? "on" : "off");
                g_cfg = next;
                log_set_debug(g_cfg.debug);
            }
            else log_msg("config reload failed; keeping last-good config");
            if(config_lock >= 0) cfg_unlock(config_lock);
        }
        if(!have_token(&g_cfg)){
            /* Poll config quickly so a token pasted right after launch is
             * picked up within seconds, not after a full poll interval. */
            int wait = base_poll > 5 ? 5 : base_poll;
            log_msg("no token in config; waiting %ds for config.json", wait);
            notify_once_boot("notoken", "No Discord token - edit config.json");
            if(sleep_stop(wait)) break;
            continue;
        }
        if(auth_token_wait_for_change(rejected_token, g_cfg.token)){
            /* 4004 is an explicit auth rejection, not a transient network
             * error. Repeated IDENTIFY with the same credential cannot heal
             * it, but poll config quickly so a newly pasted token takes effect
             * within a few seconds instead of a full poll interval. */
            int wait = base_poll > 5 ? 5 : base_poll;
            if(sleep_stop(wait)) break;
            continue;
        }
        if(rejected_token[0]) memset(rejected_token, 0, sizeof rejected_token);
        const char *qos_for_token = gw_state_qos_for_token(&s_gw, g_cfg.token);
        g_connected = 0;
        g_token_rejected = 0;
        lock_heartbeat();
        int rc = discord_connect(&s_dc, g_cfg.token, qos_for_token,
                                 s_gw.installation_id);
        lock_heartbeat();
        if(!lock_is_held()){
            log_msg("WARN: single-instance lock was lost during connect; stopping");
            break;
        }
        if(rc == -2){
            /* Keep the daemon alive, but do not identify repeatedly with a
             * credential the gateway has explicitly rejected. */
            snprintf(rejected_token, sizeof rejected_token, "%s", g_cfg.token);
            /* A READY captured during a close race may have carried a new
             * rotated token; persist it before wiping credentials or the old
             * rejected token would be retried forever. */
            persist_gateway_credentials();
            discord_clear_credentials(&s_dc);
            g_token_rejected = 1;
            snprintf(g_last_error, sizeof g_last_error,
                     "token rejected (close 4004)");
            status_flush(1);
            log_msg("WARN: token rejected by gateway (close 4004). "
                    "Update \"token\" in %s to retry", CFG_PATH);
            notify_throttled("token4004", TOKEN_REJECTED_MSG, 300);
            notify_once_boot("token4004_persist",
                             "Discord token rejected - update config.json");
            connect_failed_since_ok = 1;
            {
                /* Poll config every few seconds so pasting a fresh token
                 * clears the rejected state promptly. */
                int wait = base_poll > 5 ? 5 : base_poll;
                if(sleep_stop(wait)) break;
            }
            continue;
        }
        if(rc == -5){
            /* Permanent protocol/config rejection (close 4010-4014):
             * retrying cannot fix an invalid shard/API version/intent set. */
            discord_clear_credentials(&s_dc);
            log_msg("FATAL: gateway rejected client configuration (close 4010-4014); stopping");
            notify_throttled("gwfatal", "Discord rejected orbisRPC (protocol error)", 300);
            gw_fatal = 1;
            continue;
        }
        if(rc != 0){
            /* READY can arrive (and rotate the credential) before a later
             * drain/heartbeat failure aborts the connect. Persist anything
             * captured first: clearing it would leave a token Discord has
             * already replaced, which is exactly the permanent 4004 state. */
            persist_gateway_credentials();
            discord_clear_credentials(&s_dc);
            int wait = reconnect_delay(&conn_fails, base_poll, &jctr);
            if(rc == -4 && wait < 60) wait = 60; /* 4008 rate limit */
            /* Only alert after a failure is clearly not a one-off blip
             * (3 consecutive failed attempts), and throttle hard. The daemon
             * itself keeps retrying quietly either way. */
            if(conn_fails >= 3)
                notify_throttled("connect", "Reconnecting to Discord...", 600);
            connect_failed_since_ok = 1;
            if(rc == -4){
                log_msg("gateway rate limited (close 4008); retry in %ds", wait);
                snprintf(g_last_error, sizeof g_last_error,
                         "rate limited (close 4008)");
            } else {
                log_msg("gateway connect failed (attempt %d); retry in %ds",
                        conn_fails, wait);
                snprintf(g_last_error, sizeof g_last_error,
                         "connect failed (attempt %d)", conn_fails);
            }
            status_flush(1);
            if(sleep_stop(wait)) break;
            continue;
        }
        persist_gateway_credentials();
        g_connected = 1;
        g_token_rejected = 0;
        g_last_error[0] = 0;
        status_flush(1);
        if(!announced_connected || connect_failed_since_ok){
            notify_show("Connected to Discord");
            announced_connected = 1;
            connect_failed_since_ok = 0;
            log_msg("notify: %s",
                    conn_fails > 0 ? "connected after failed attempts"
                                   : "connected (first)");
        }
        if(conn_fails > 0)
            log_msg("gateway connected after %d failures", conn_fails);
        conn_fails = 0;
        n_reconnects++;
        backoff = g_cfg.poll_interval_s; /* success resets backoff */
        if(backoff < 5) backoff = 5;
        if(backoff > 60) backoff = 60;

        /* s_sess.last/s_sess.started live OUTSIDE the session loop so the playing timer
         * survives gateway reconnects (same game keeps its original start).
         * A reconnect re-posts presence only when needed, timer intact.
         * (State itself lives in file-scope s_sess; see daemon.h.) */
        /* Fresh (re)connect invalidates whatever Discord shows: re-post the
         * current state (game via need_post below, home via s_sess.home_posted
         * reset) so a drop can never leave a stale/blank tile behind. */
        s_sess.home_posted = 0;
        s_settings_posted = 0;
        s_browser_posted = 0;
        /* Resume window: if the same title vanishes briefly (detection
         * flicker, quick menu hop) and returns within 10 minutes, the
         * timer resumes instead of resetting to 0:00.
         * (prev_* live in file-scope s_sess; see daemon.h.) */
        /* Cross-restart resume: a previous run's session (saved on every
         * transition) seeds the resume window, so reboots and updates
         * keep the timer instead of resetting it. */
        {
            if(!s_sess.sess_restored){
                s_sess.sess_restored = 1;
                FILE *sf = fopen("/data/orbisRPC/session.json", "rb");
                if(sf){
                    fseek(sf, 0, SEEK_END);
                    long ssz = ftell(sf);
                    fseek(sf, 0, SEEK_SET);
                    if(ssz > 0 && ssz < 1024){
                        char *sb = (char*)malloc((size_t)ssz + 1);
                        if(sb && fread(sb, 1, (size_t)ssz, sf) == (size_t)ssz){
                            sb[ssz] = 0;
                            jl_val_t *sr = jl_parse(sb, (size_t)ssz);
                            if(sr && sr->type == JL_OBJECT){
                                const jl_val_t *t = jl_obj_get(sr, "title_id");
                                const jl_val_t *s2 = jl_obj_get(sr, "started");
                                if(t && t->type == JL_STRING && t->str &&
                                   s2 && s2->type == JL_NUMBER){
                                    /* Validate before trusting: 9-char id,
                                     * sane epoch (2020-2100). A corrupt file
                                     * must never seed a bogus timer. */
                                    if(daemon_session_restore_valid(t->str, t->strlen,
                                                                    s2->num)){
                                        int64_t st = (int64_t)s2->num;
                                        strncpy(s_sess.prev_tid, t->str, sizeof s_sess.prev_tid-1);
                                        s_sess.prev_started = st;
                                        /* Wall saved_at can't mix with the
                                         * monotonic resume window: start the
                                         * window at boot. Same title seen
                                         * within minutes of boot resumes. */
                                        s_sess.prev_end = orbis_mono_s();
                                        log_msg("session restored: %s (timer may resume)",
                                                s_sess.prev_tid);
                                    } else {
                                        log_msg("session file failed validation; starting fresh");
                                    }
                                }
                                jl_free(sr);
                            }
                            free(sb);
                        } else if(sb) free(sb);
                    }
                    fclose(sf);
                }
            }
        }
        /* Transition debounce: shell flickers during launches, so a new
         * title (or disappearance) needs consecutive polls (2 at ~1s).
         * (Counters live in file-scope s_sess; see daemon.h.) */
        int64_t last_poll = 0;
        int64_t last_alive = 0;
        /* re-post after every (re)connect so Discord never sticks on stale */
        int need_post = s_sess.active && s_sess.last[0];
        while(!s_stop){ /* inner: live session, serviced every second */
            /* Keep the single-instance lock fresh on EVERY tick, not only in
             * sleep_stop(): before this, a healthy connected daemon let its
             * lock age past 60s, so any relaunch/autorun stole it and ran a
             * second daemon concurrently -- the root of token/4004 chaos. */
            lock_heartbeat();
            if(!lock_is_held()){
                log_msg("WARN: single-instance lock was lost; stopping to avoid a duplicate daemon");
                s_stop = 1;
                break;
            }
            /* Poll every tick, not every detect poll: STOP must land within a
             * second even while a title is being resolved. */
            int64_t now = orbis_mono_s();
            if(now - s_sess.last_tsync >= 3600){ s_sess.last_tsync = now; if(time_sync() == 0) time_apply_offset(); }
            if(now != last_poll){
                last_poll = now;
                if(now - last_alive >= 60){
                    last_alive = now;
                    log_msg("alive: %s", s_sess.active ? s_sess.last : "idle");
                }
                /* State reconciliation: re-post current presence every
                 * presence_reconcile_s (default 15 min, 0 disables) so a
                 * silently desynced tile (dropped update, stale cache,
                 * missed reconnect) heals itself without any state change.
                 * Timer/source values are re-read at post time, so this
                 * never disturbs a live session. */
                {
                    int recon_s = g_cfg.presence_reconcile_s;
                    if(recon_s > 0){
                        if(s_sess.last_reconcile == 0) s_sess.last_reconcile = now;
                        /* Human-like +/-10% jitter derived from the last
                         * reconcile time so the heal cadence is not a strict
                         * metronome, while staying bounded and deterministic
                         * within a session. */
                        unsigned h = (unsigned)s_sess.last_reconcile * 2654435761u;
                        int span = recon_s / 5;
                        int jit = span > 0 ? (int)((h >> 16) % (unsigned)(span + 1)) - span / 2 : 0;
                        int64_t due = (int64_t)recon_s + jit;
                        if(due < 1) due = 1;
                        if(now - s_sess.last_reconcile >= due){
                            s_sess.last_reconcile = now;
                            if(s_sess.active && s_sess.last[0]) need_post = 1;
                            else s_sess.home_posted = 0;
                            log_msg("reconcile: reposting current state");
                        }
                    }
                }
                /* Periodic local status receipt (throttled inside). */
                status_flush(0);
                /* Hourly health metrics: uptime, posts, reconnects, fails. */
                if(now - last_health >= 3600){
                    last_health = now;
                    log_msg("HEALTH: %lldh uptime, %u posts, %u reconnects, %d recent fails",
                            (long long)((now - boot_mono) / 3600),
                            n_posts, n_reconnects, conn_fails);
                }
                /* A boot that survives HEALTH_STABLE_SECS of runtime was
                 * healthy: clear the unclean-boot marker so only real
                 * crashes count toward safe mode. */
                if(!s_sess.healthy_marked && now - boot_mono >= HEALTH_STABLE_SECS){
                    s_sess.healthy_marked = 1;
                    health_mark_healthy();
                    log_msg("health: boot marked healthy");
                }
                char name[128] = "";
                int scan_unknown = 0;
                    {
                    int dr = detect_current_game(name, sizeof name, NULL, 0);
                    /* -2 uncertain and -3 system app covering a live game both
                     * mean hold. They are logged apart because only one says
                     * the daemon has lost its view of the console. Both must
                     * suppress the clear path below: neither is a close. */
                    scan_unknown = (dr == -2 || dr == -3);
                    if(dr == -2) log_dbg("detect read failed; holding");
                    else if(dr == -3) log_dbg("system UI in front; holding %s", s_sess.last);
                    if(scan_unknown) name[0] = 0;
                    }
                    /* Settings screen. Only a definite answer moves the state:
                     * a probe that cannot see kern.msgbuf leaves the s_sess.last known
                     * value alone instead of flapping the presence off and on. */
                    {
                    int sstate = detect_settings_active();
                    if(sstate >= 0 && sstate != s_in_settings){
                        s_in_settings = sstate;
                        log_msg("settings screen: %s", sstate ? "in" : "out");
                        /* Leaving Settings always hands control back to the
                         * normal path below: re-arm the game post, and re-arm
                         * the home post so returning to the home screen is
                         * allowed to speak again. Previously this only set
                         * need_post, which the home-screen branch below never
                         * looks at, so leaving Settings wedged the daemon. */
                        if(!sstate){
                            s_settings_posted = 0;
                            need_post = s_sess.active && s_sess.last[0];
                            s_sess.home_posted = 0;
                        }
                    }
                    }

                    /* Browser: same shape as Settings. Probed only when
                     * Settings is not in front, so Settings keeps priority
                     * when both would match. */
                    int bstate = (s_in_settings == 1) ? -1 : detect_browser_active();
                    if(bstate >= 0 && bstate != s_in_browser){
                        s_in_browser = bstate;
                        log_msg("browser screen: %s", bstate ? "in" : "out");
                        if(!bstate){
                            s_browser_posted = 0;
                            need_post = s_sess.active && s_sess.last[0];
                            s_sess.home_posted = 0;
                        }
                    }
                    /* While Settings is up it replaces the whole presence: its
                     * own name, no artwork, no timer, no small icon. The game
                     * underneath keeps `s_sess.started`, so returning restores the
                     * original elapsed time rather than restarting the clock.
                     * It also counts as "hold" below -- Settings must never
                     * look like a game closing. */
                    int in_settings = (s_in_settings == 1);
                    int in_browser = (s_in_settings != 1 && s_in_browser == 1);
                    /* Neither may look like a game closing. */
                    if(in_settings || in_browser) scan_unknown = 1;
                    /* Visibility gates. Detection always runs; this only
                     * decides whether Discord is told about it.
                     *
                     * "Don't send" is safe wherever something could be
                     * running underneath -- Settings, the browser, a media app,
                     * homebrew. Home is the exception: nothing is underneath
                     * there, so a closed game must be cleared rather than held,
                     * otherwise the tile would linger forever. */
                    const char *cur_tid_now = detect_last_titleid();
                    int gate_idle    = g_cfg.show_idle    == 0;
                    int gate_media   = (g_cfg.show_media   == 0) &&
                                       cur_tid_now && detect_media_type(cur_tid_now) == 3;
                    int gate_homebrew = (g_cfg.show_homebrew == 0) &&
                                        is_homebrew_id(cur_tid_now);
                    if(in_settings && gate_idle) log_dbg("presence: settings suppressed");
                    else if(in_settings && !s_settings_posted){
                        char st[160], det[160];
                        firmware_state_line(st, sizeof st, "PlayStation 4", "settings");
                        details_for_settings(det, sizeof det);
                        int pr = discord_set_presence_ex(&s_dc, st[0]?st:NULL,
                            "PlayStation 4", det,
                            g_cfg.asset_idle, NULL,
                            "settings", g_cfg.application_id, NULL,
                            large_art_url(), NULL, 0);
                        if(pr >= 0){
                            log_msg(pr ? "presence: settings (queued)"
                                       : "presence: settings");
                            s_settings_posted = 1;
                            n_posts++;
                        } else {
                            log_msg("settings presence send failed; will retry");
                        }
                    } else if(in_browser && gate_idle) log_dbg("presence: browser suppressed");
                    else if(in_browser && !s_browser_posted){
                        /* Standalone presence: its own name, line and artwork,
                         * no timer and no badge. A game may be running
                         * underneath; it comes back on its own when the
                         * browser closes. */
                        char st[160];
                        firmware_state_line(st, sizeof st, "PlayStation 4", "browser");
                        int pr = discord_set_presence_ex(&s_dc, st[0]?st:NULL,
                            "PlayStation 4", "Using Web Browser",
                            NULL, NULL,
                            "browser", g_cfg.application_id, NULL,
                            browser_art_url(), NULL, 0);
                        if(pr >= 0){
                            log_msg(pr ? "presence: browser (queued)"
                                       : "presence: browser");
                            s_browser_posted = 1;
                            n_posts++;
                        } else {
                            log_msg("browser presence send failed; will retry");
                        }
                    }
                    else if(in_settings || in_browser){
                        /* Settings/browser already posted (or suppressed):
                         * hold this poll. Falling through to the game branch
                         * let the periodic reconcile overwrite "In Settings". */
                    }

                /* Settings or the browser has already spoken for this poll:
                 * skip the whole game/home/clear decision below rather than
                 * letting a stale name or a pending miss counter fight it. */
                else if(name[0]){
                    const char *cur_tid = detect_last_titleid();
                    if(!cur_tid) cur_tid = "";
                    if(!strcmp(cur_tid, s_sess.cand_title)){
                        s_sess.cand_hits++;
                    } else {
                        strncpy(s_sess.cand_title, cur_tid, sizeof s_sess.cand_title-1);
                        s_sess.cand_title[sizeof s_sess.cand_title-1] = 0;
                        s_sess.cand_hits = 1;
                    }
                    s_sess.miss_hits = 0;
                    if(s_sess.cand_hits >= 2){
                    if(!s_sess.active || strcmp(cur_tid,s_sess.sess_tid)!=0){
                        /* Switching away from a live session: bank its time.
                         * (Fresh starts and resumes have nothing to bank;
                         * the clear path already banked ended sessions.) */
                        if(s_sess.active && s_sess.sess_tid[0] &&
                           strcmp(cur_tid,s_sess.sess_tid)!=0)
                            ledger_append(s_sess.sess_tid, s_sess.last, s_sess.started, time_fixed());
                        s_sess.active = 1;
                        strncpy(s_sess.sess_tid, cur_tid, sizeof s_sess.sess_tid-1);
                        strncpy(s_sess.last, name, sizeof s_sess.last-1);
                        s_sess.last[sizeof s_sess.last-1] = 0;
                        if(!strcmp(cur_tid, s_sess.prev_tid) &&
                           s_sess.prev_started > 0 &&
                           now - s_sess.prev_end < 600){
                            s_sess.started = s_sess.prev_started;
                            log_msg("SESSION_RESUMED title=%s (gap %llds, timer kept)",
                                    cur_tid[0]?cur_tid:"?", (long long)(now - s_sess.prev_end));
                        } else {
                            s_sess.started = time_fixed();
                        }
                        need_post = 1;
                        log_msg("GAME_DETECTED title=%s name=%s", cur_tid[0]?cur_tid:"?", name);
                        art_cache_clear();
                        sess_save(cur_tid, name, s_sess.started);
                        /* No metadata is written to config.json any more.
                         * detect.c persists id+name+cover to games_cache.json
                         * when a title resolves; that file is the only place
                         * the daemon learns anything. config.json keeps only
                         * operator settings and hand-edited overrides. */
                    } else if(strcmp(name,s_sess.last)!=0){
                        strncpy(s_sess.last, name, sizeof s_sess.last-1);
                        s_sess.last[sizeof s_sess.last-1] = 0;
                        need_post = 1;
                    }
                    /* A media app or homebrew title that is switched off is
                     * never announced. Sending nothing leaves whatever was
                     * s_sess.last posted standing, so a game underneath keeps
                     * showing and an empty console simply stays quiet. */
                    int gate_this_title = gate_media || gate_homebrew;
                    if(need_post && gate_this_title){
                        log_dbg("presence: %s suppressed", s_sess.last);
                        need_post = 0;
                    }
                    if(need_post){
                        /* name / details / state: what is playing, where it
                         * is, and the firmware. Per-title presence overrides
                         * (config/custom.json details/state/template) win
                         * when present; template expands %tokens%. */
                        char gst[160], gdet[160];
                        custom_entry_t ce;
                        int have_ce = (custom_lookup_local(s_sess.sess_tid, &ce) == 0);
                        char cstate[160] = "", cdet[160] = "";
                        if(have_ce){
                            char fw[16];
                            current_fw(fw, sizeof fw);
                            if(ce.tmpl[0])
                                expand_presence(cdet, sizeof cdet, ce.tmpl,
                                                s_sess.last, s_sess.sess_tid, fw);
                            else if(ce.details[0])
                                expand_presence(cdet, sizeof cdet, ce.details,
                                                s_sess.last, s_sess.sess_tid, fw);
                            if(ce.state[0])
                                expand_presence(cstate, sizeof cstate, ce.state,
                                                s_sess.last, s_sess.sess_tid, fw);
                        }
                        if(cstate[0]) snprintf(gst, sizeof gst, "%s", cstate);
                        else firmware_state_line(gst, sizeof gst, s_sess.last,
                                                 s_sess.sess_tid);
                        const char *state = gst[0] ? gst : NULL;
                        if(cdet[0]) snprintf(gdet, sizeof gdet, "%s", cdet);
                        else details_for_game(s_sess.sess_tid, s_sess.last,
                                              gdet, sizeof gdet);
                        const char *details = gdet;
                        const char *tart = detect_last_art();
                        /* Playback queue of one: only clear need_post after
                         * the bytes actually go out. A failed send stays
                         * queued and rides the next tick/reconnect. */
                        int pr = discord_set_presence_ex(&s_dc, state, s_sess.last, details,
                            NULL, g_cfg.asset_playing,
                            s_sess.sess_tid[0]?s_sess.sess_tid:NULL, g_cfg.application_id,
                            g_cfg.art_base_url, tart,
                            small_art_url(), s_sess.started);
                        if(pr >= 0){
                            if(pr) log_msg("presence: %s (queued)", s_sess.last);
                            else   log_msg("presence: %s", s_sess.last);
                            pres_set(&s_sess.pres, PS_GAME);
                            n_posts++;
                            s_sess.active = 1; need_post = 0;
                        } else {
                            log_msg("presence send failed; will retry");
                        }
                    }
                    }
                }else if(s_sess.active && !scan_unknown){
                    s_sess.cand_title[0] = 0;
                    s_sess.cand_hits = 0;
                    if(++s_sess.miss_hits >= 2){
                        int cr = discord_clear_presence(&s_dc);
                        if(cr < 0){
                            /* Keep session state so the next poll retries. */
                            log_msg("presence clear failed; will retry");
                        } else {
                            log_msg(cr ? "presence cleared (queued)"
                                       : "presence cleared");
                            pres_set(&s_sess.pres, PS_NONE);
                            ledger_append(s_sess.sess_tid, s_sess.last, s_sess.started, time_fixed());
                            strncpy(s_sess.prev_tid, s_sess.sess_tid, sizeof s_sess.prev_tid-1);
                            s_sess.prev_started = s_sess.started;
                            s_sess.prev_end = now;
                            remove("/data/orbisRPC/session.json");
                            s_sess.last[0]=0; s_sess.sess_tid[0]=0; s_sess.active=0; s_sess.started=0;
                            s_sess.home_posted = 0;
                        }
                    }
                } else if(!gate_idle && !s_sess.home_posted && !scan_unknown){
                    /* Home screen support: no game running. Post a timerless
                     * home presence once (instead of bare online), clear it
                     * the moment a game commits. */
                    char hst[160], hdet[160];
                    firmware_state_line(hst, sizeof hst, "PlayStation 4", "home");
                    const char *state = hst[0] ? hst : NULL;
                    details_for_home(hdet, sizeof hdet);
                    int hpr = discord_set_presence_ex(&s_dc, state,
                        "PlayStation 4",
                        hdet,
                        g_cfg.asset_idle, NULL, "home",
                        g_cfg.application_id, g_cfg.art_base_url,
                        large_art_url(), NULL, 0);
                    if(hpr >= 0){
                        log_msg(hpr ? "presence: home (queued)" : "presence: home");
                        pres_set(&s_sess.pres, PS_HOME);
                        n_posts++;
                        s_sess.home_posted = 1;
                    } else {
                        log_msg("home presence send failed; will retry");
                    }
                }
            }

            /* service the gateway every pass (~1s): heartbeats must never be
             * more than a second or two late or the server drops us */
            int tr = discord_tick(&s_dc);
            persist_gateway_credentials();
                if(tr == -2){
                /* Token rejected mid-session: wait for a credential change. */
                snprintf(rejected_token, sizeof rejected_token, "%s", g_cfg.token);
                g_connected = 0;
                g_token_rejected = 1;
                snprintf(g_last_error, sizeof g_last_error,
                         "token rejected (close 4004)");
                status_flush(1);
                log_msg("WARN: token rejected (close 4004). Update %s to retry", CFG_PATH);
                notify_throttled("token4004", TOKEN_REJECTED_MSG, 300);
                ws_close(&s_dc.ws);
                pres_set(&s_sess.pres, PS_NONE);
                break;
            }
            if(tr == -3){
                int wait = reconnect_delay(&conn_fails, base_poll, &jctr);
                g_connected = 0;
                snprintf(g_last_error, sizeof g_last_error, "invalid session");
                status_flush(1);
                log_msg("invalid session; fresh identify (attempt %d) in %ds",
                        conn_fails, wait);
                ws_close(&s_dc.ws);
                pres_set(&s_sess.pres, PS_NONE);
                if(sleep_stop(wait)) break;
                break;
            }
            if(tr == -5){
                g_connected = 0;
                snprintf(g_last_error, sizeof g_last_error,
                         "gateway rejected client configuration");
                status_flush(1);
                log_msg("FATAL: gateway rejected client configuration mid-session (close 4010-4014); stopping");
                notify_throttled("gwfatal", "Discord rejected orbisRPC (protocol error)", 300);
                ws_close(&s_dc.ws);
                pres_set(&s_sess.pres, PS_NONE);
                gw_fatal = 1;
                break;
            }
            if(tr != 0){
                int wait = reconnect_delay(&conn_fails, base_poll, &jctr);
                if(tr == -4 && wait < 60) wait = 60; /* 4008 rate limit */
                g_connected = 0;
                if(tr == -4){
                    snprintf(g_last_error, sizeof g_last_error,
                             "rate limited (close 4008)");
                    log_msg("gateway rate limited (close 4008); reconnecting in %ds", wait);
                } else {
                    snprintf(g_last_error, sizeof g_last_error,
                             "gateway dropped (attempt %d)", conn_fails);
                    log_msg("gateway dropped (attempt %d); reconnecting in %ds",
                            conn_fails, wait);
                }
                status_flush(1);
                ws_close(&s_dc.ws);
                pres_set(&s_sess.pres, PS_NONE);
                if(sleep_stop(wait)) break;
                break;
            }

            for(int i = 0; i < 10 && !s_stop; i++) usleep(100000);
        }
        if(s_stop && s_dc.connected) discord_clear_presence(&s_dc);
        discord_clear_credentials(&s_dc);
        ws_close(&s_dc.ws);
        if(g_connected){ g_connected = 0; status_flush(1); }
    }
    /* Session file already reflects the live session (saved on every
     * transition), so shutdown is: clear presence (above), release the
     * lock so a successor starts immediately, close the log. */
    lock_release();
    g_connected = 0;
    status_flush(1); /* before zeroing token: hash must identify the saved token */
    memset(g_cfg.token, 0, sizeof g_cfg.token);
    memset(rejected_token, 0, sizeof rejected_token);
    memset(s_pending_rotated, 0, sizeof s_pending_rotated);
    gw_state_defaults(&s_gw);
    s_gw_loaded = 0;
    s_gw_dirty = 0;
    discord_clear_credentials(&s_dc);
    health_mark_clean();
    log_close();
    return exit_code;
}
