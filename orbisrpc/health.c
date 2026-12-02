/* health.c - unclean-boot marker + consecutive-crash counter + rollback.
 *
 * Correct semantics: a normal reboot must NEVER count as a crash.
 *   boot N:   write boot.dirty marker
 *   healthy:  (stable runtime) remove marker + reset crash.count to 0
 *   boot N+1: marker present? previous boot died before healthy -> count++.
 *             marker absent?  previous boot was clean -> keep count (0).
 *   3 consecutive unclean boots -> safe mode.
 */
#include "health.h"
#include "updater.h"
#include "log.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>

#ifdef HEALTH_TESTABLE
static char g_base[256] = "/data/orbisRPC";
void health_set_base(const char *dir){
    if(dir && dir[0]){
        snprintf(g_base, sizeof g_base, "%s", dir);
        g_base[sizeof g_base - 1] = 0;
    }
}
static void crash_path(char *out, size_t cap){
    snprintf(out, cap, "%s/crash.count", g_base);
}
static void dirty_path(char *out, size_t cap){
    snprintf(out, cap, "%s/boot.dirty", g_base);
}
#else
static void crash_path(char *out, size_t cap){
    snprintf(out, cap, "%s", CRASH_PATH);
}
static void dirty_path(char *out, size_t cap){
    snprintf(out, cap, "%s", DIRTY_PATH);
}
#endif

static int path_exists(const char *p){
    struct stat st;
    return stat(p, &st) == 0;
}

static int read_count(void){
    char cp[320];
    crash_path(cp, sizeof cp);
    FILE *f = fopen(cp, "rb");
    if(!f) return 0;
    int n = 0;
    if(fscanf(f, "%d", &n) != 1) n = 0;
    fclose(f);
    if(n < 0) n = 0;
    if(n > 1000) n = 1000;
    return n;
}

#ifdef HEALTH_TESTABLE
static int fail_sync;
void health_fail_sync_for_test(int fail){ fail_sync = fail; }
#endif

static int sync_health_fd(int fd){
#ifdef HEALTH_TESTABLE
    if(fail_sync){ errno = EIO; return -1; }
#endif
    int rc;
    do { rc = fsync(fd); } while(rc == -1 && errno == EINTR);
    return rc;
}

/* Do not replace the previous decision on any writeback failure. */
static void write_state(const char *path, const char *value){
    char tmp[352];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *f = fopen(tmp, "wb");
    if(!f){ log_msg("health: cannot stage boot state"); return; }
    int ok = fputs(value, f) >= 0 && fflush(f) == 0;
    if(ok){
        int fd = fileno(f);
        ok = fd >= 0 && sync_health_fd(fd) == 0;
    }
    if(fclose(f) != 0) ok = 0;
    if(ok && rename(tmp, path) == 0) return;
    log_msg("health: boot-state writeback failed");
    remove(tmp);
}

static void write_count(int n){
    char cp[320], value[32];
    crash_path(cp, sizeof cp);
    snprintf(value, sizeof value, "%d\n", n);
    write_state(cp, value);
}

static void write_dirty(void){
    char dp[320];
    dirty_path(dp, sizeof dp);
    write_state(dp, "dirty\n");
}

static void clear_path(const char *p){
    remove(p);
}

int health_boot_note_crash(void){
    char dp[320];
    dirty_path(dp, sizeof dp);
    int unclean = path_exists(dp);
    int n = read_count();
    /* Marker first, count second: a crash between the two still leaves
     * the marker behind, so the death is counted next boot instead of
     * being lost. */
    write_dirty();
    if(unclean){
        n += 1;
        write_count(n);
    }
    return n >= SAFE_THRESHOLD ? 1 : 0;
}

void health_mark_healthy(void){
    char cp[320], dp[320];
    crash_path(cp, sizeof cp);
    dirty_path(dp, sizeof dp);
    clear_path(dp);
    clear_path(cp);
}

void health_mark_clean(void){
    health_mark_healthy();
}
