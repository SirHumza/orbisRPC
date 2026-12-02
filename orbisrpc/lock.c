/* lock.c - pid lockfile with stale detection. No flock on PS4 libc,
 * so use atomic create (O_CREAT|O_EXCL) + process-table liveness
 * (sysctl, no signals needed in spawned context). */
#include "lock.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#ifdef ORBISRPC_SDK_PAYLOAD
#include <sys/types.h>
#include <sys/sysctl.h>
#include "procwalk.h"
/* Is `pid` still a live spawned payload?
 *
 * Field offsets inside a kinfo_proc record are not self-describing and shift
 * between firmwares, so a name-plus-offset lookup silently fails on newer
 * firmware: it reports live peers as dead, so a second daemon reclaims the
 * lock while the first is still running and both fight over the gateway
 * (observed on 13.52 as doubled + torn log lines and dueling sessions).
 *
 * Search every matching "Payload" record, not just the first. Fall back
 * to the table-wide search only when that process name is absent.
 * An unavailable or malformed table cannot disprove a live peer. */
static int pid_live(int pid){
    if(pid <= 0 || pid == (int)getpid()) return 0;
    int mib[4] = { 1, 14, 8, 0 };
    size_t sz = 0;
    if(sysctl(mib, 4, NULL, &sz, NULL, 0) != 0) return 1;
    static unsigned char buf[256*1024];
    if(sz == 0 || sz > sizeof buf) return 1;
    if(sysctl(mib, 4, buf, &sz, NULL, 0) != 0 || sz > sizeof buf) return 1;
    int rc = procwalk_named_records_have_i32(buf, sz, "Payload", pid);
    if(rc != -2) return rc != 0; /* unknown or matched: do not reclaim */
    return procwalk_any_record_has_i32(buf, sz, pid) != 0;
}
#else
#include <signal.h>
static int pid_live(int pid){
    if(pid == (int)getpid()) return 0; /* own stale lock: never "live" */
    if(kill(pid, 0) == 0) return 1;
    if(errno == EPERM) return 1;
    return 0;
}
#endif

static int s_held = 0;

int lock_acquire(void){
    int fd = open(LOCK_PATH, O_CREAT|O_EXCL|O_WRONLY, 0644);
    if(fd >= 0){
        char b[32];
        int n = snprintf(b, sizeof b, "%d\n", (int)getpid());
        if(n > 0) (void)write(fd, b, (size_t)n);
        close(fd);
        s_held = 1;
        return 0;
    }
    /* Exists: check liveness of the holder. */
    FILE *f = fopen(LOCK_PATH, "rb");
    if(!f) return -1;
    int pid = 0;
    if(fscanf(f, "%d", &pid) != 1) pid = 0;
    fclose(f);
    if(pid_live(pid)) return 1; /* live peer: stand down */
    /* Stale (holder dead or unreadable pid): reclaim. */
    remove(LOCK_PATH);
    fd = open(LOCK_PATH, O_CREAT|O_EXCL|O_WRONLY, 0644);
    if(fd < 0){
        /* Lost the race: re-check once — a live peer may hold it now. */
        f = fopen(LOCK_PATH, "rb");
        if(f){
            pid = 0;
            if(fscanf(f, "%d", &pid) != 1) pid = 0;
            fclose(f);
            if(pid_live(pid)) return 1;
        }
        return -1;
    }
    {
        char b[32];
        int n = snprintf(b, sizeof b, "%d\n", (int)getpid());
        if(n > 0) (void)write(fd, b, (size_t)n);
        close(fd);
    }
    s_held = 1;
    return 0;
}

void lock_release(void){
    if(s_held){ remove(LOCK_PATH); s_held = 0; }
}
