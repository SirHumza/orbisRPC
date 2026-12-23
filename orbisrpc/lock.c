/* lock.c - single-instance lockfile with heartbeat staleness and PID liveness.
 *
 * Atomic create (O_CREAT|O_EXCL) claims the lock; the holder rewrites it
 * every few seconds (lock_heartbeat, called from every daemon tick). A lock
 * whose mtime is stale AND whose holder PID is gone (or fails to refresh
 * during a short grace window) is reclaimed by atomically renaming it away,
 * so two contenders can never unlink each other's fresh lock.
 *
 * Heartbeat cadence uses the monotonic clock, never the wall clock: an NTP
 * step must not silently stop the heartbeat and let a second daemon steal
 * the lock.
 *
 * No process-table walking: that drifted across firmware versions. */
#include "lock.h"
#include "clock.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>

/* Wall-clock seconds a live holder gets to refresh a lock that looks stale
 * (covers a forward clock jump) before we treat it as wedged. */
#define STALE_CONFIRM_MS 6000
/* A freshly-created but still-empty lock (holder between open and write). */
#define EMPTY_LOCK_GRACE_S 2

static int s_held = 0;
static int64_t s_last_touch = 0;   /* monotonic seconds */
static dev_t s_dev = 0;
static ino_t s_ino = 0;

static void write_pid(int fd){
    char b[32];
    int n = snprintf(b, sizeof b, "%d\n", (int)getpid());
    if(n <= 0) return;
    size_t off = 0, total = (size_t)n;
    while(off < total){
        ssize_t w = write(fd, b + off, total - off);
        if(w < 0 && errno == EINTR) continue;
        if(w <= 0) break;
        off += (size_t)w;
    }
}

static int read_pid_fd(int fd){
    char b[32];
    if(lseek(fd, 0, SEEK_SET) < 0) return 0;
    ssize_t n = read(fd, b, sizeof b - 1);
    if(n <= 0) return 0;
    b[n] = 0;
    char *end = NULL;
    long v = strtol(b, &end, 10);
    if(end == b || v <= 0 || v > INT_MAX) return 0;
    return (int)v;
}

static int read_pid(void){
    int fd = open(LOCK_PATH, O_RDONLY);
    if(fd < 0) return 0;
    int pid = read_pid_fd(fd);
    close(fd);
    return pid;
}

/* 1 only when the kernel definitively says there is no such process. */
static int pid_definitely_gone(int pid){
    if(pid <= 0) return 0;
    if(kill(pid, 0) == 0) return 0;
    return errno == ESRCH;
}

int lock_is_stale(long age_s){
    return age_s < 0 || age_s >= LOCK_STALE_S;
}

/* Atomically move the judged-dead lock out of the way. Returns 0 to retry
 * create, 1 if the file changed (peer recovered / disappeared) and -1 on
 * unexpected error. */
static int reclaim_lock(const struct stat *seen, int attempt){
    char tmp[sizeof LOCK_PATH + 64];
    int n = snprintf(tmp, sizeof tmp, "%s.reclaim.%d.%d",
                     LOCK_PATH, (int)getpid(), attempt);
    if(n <= 0 || (size_t)n >= sizeof tmp) return -1;
    struct stat st2;
    if(stat(LOCK_PATH, &st2) != 0) return errno == ENOENT ? 0 : -1;
    if(st2.st_dev != seen->st_dev || st2.st_ino != seen->st_ino ||
       st2.st_mtime != seen->st_mtime)
        return 1;
    if(rename(LOCK_PATH, tmp) != 0)
        return errno == ENOENT ? 0 : -1;
    (void)remove(tmp);
    return 0;
}

int lock_acquire(void){
    s_held = 0;
    s_last_touch = 0;
    s_dev = 0;
    s_ino = 0;
    for(int attempt = 0; attempt < 6; attempt++){
        int fd = open(LOCK_PATH, O_CREAT|O_EXCL|O_WRONLY, 0644);
        if(fd >= 0){
            write_pid(fd);
            struct stat fst;
            if(fstat(fd, &fst) == 0){ s_dev = fst.st_dev; s_ino = fst.st_ino; }
            close(fd);
            s_held = 1;
            s_last_touch = orbis_mono_s();
            return 0;
        }
        if(errno != EEXIST) return -1;
        struct stat st;
        if(stat(LOCK_PATH, &st) != 0){
            if(errno == ENOENT) continue; /* released between open and stat */
            return -1;
        }
        int pid = read_pid();
        long age = (long)(time(NULL) - st.st_mtime);
        int stale = 0;
        if(pid == (int)getpid()){
            /* Left behind by an in-process retry (supervisor): ours. */
            stale = 1;
        } else if(pid <= 0){
            /* Corrupt/empty or future-dated lock after a backward clock step.
             * A holder writing its pid is quick; anything older is debris. */
            stale = (age >= EMPTY_LOCK_GRACE_S || age <= -LOCK_STALE_S);
        } else if(pid_definitely_gone(pid)){
            stale = 1; /* crashed holder: reclaim immediately */
        } else if(age >= LOCK_STALE_S){
            /* PID still exists but mtime is old: could be a wedged holder OR
             * a live holder right after a forward clock jump (NTP step).
             * Watch for a refresh / exit before deciding. */
            int refreshed = 0, gone = 0;
            for(int ms = 0; ms < STALE_CONFIRM_MS; ms += 250){
                struct stat st3;
                int p3;
                if(stat(LOCK_PATH, &st3) != 0 ||
                   st3.st_dev != st.st_dev || st3.st_ino != st.st_ino ||
                   st3.st_mtime != st.st_mtime){ refreshed = 1; break; }
                p3 = read_pid();
                if(p3 != pid){ gone = 1; break; } /* crashed or replaced */
                if(pid_definitely_gone(p3)){ gone = 1; break; }
                usleep(250000);
            }
            /* refreshed -> live holder after clock jump: stand down.
             * gone      -> holder exited/replaced while we watched: reclaim.
             * unchanged -> wedged holder or reused PID: reclaim. */
            stale = refreshed ? 0 : 1;
            (void)gone;
        } else {
            stale = 0;
        }
        if(!stale) return 1; /* live peer: stand down (or wait in caller) */
        int rc = reclaim_lock(&st, attempt);
        if(rc < 0) return -1;
        if(rc == 1) continue;
        /* loop and try O_EXCL create again */
    }
    return -1;
}

int lock_is_held(void){ return s_held; }

void lock_heartbeat(void){
    if(!s_held) return;
    int64_t now = orbis_mono_s();
    if(s_last_touch && now >= s_last_touch &&
       now - s_last_touch < LOCK_HEARTBEAT_S) return;
    int fd = open(LOCK_PATH, O_WRONLY);
    if(fd < 0){
        if(errno == ENOENT){
            /* Someone deleted the lock while we still own the instance: try to
             * recreate it atomically so a third launch still sees one owner. */
            fd = open(LOCK_PATH, O_CREAT|O_EXCL|O_WRONLY, 0644);
            if(fd >= 0){
                write_pid(fd);
                struct stat fst;
                if(fstat(fd, &fst) == 0){ s_dev = fst.st_dev; s_ino = fst.st_ino; }
                close(fd);
                s_last_touch = now;
                return;
            }
        }
        s_held = 0; /* lost the lock; caller must stop rather than run twice */
        return;
    }
    struct stat st;
    if(fstat(fd, &st) != 0 || st.st_dev != s_dev || st.st_ino != s_ino){
        /* A successor owns the lock now. Never overwrite its file. */
        close(fd);
        s_held = 0;
        return;
    }
    if(ftruncate(fd, 0) == 0){
        (void)lseek(fd, 0, SEEK_SET);
        write_pid(fd);
    }
    close(fd);
    s_last_touch = now;
}

void lock_release(void){
    if(!s_held) return;
    /* Only remove the lock if it is still our inode and still names us;
     * never delete a successor's lock. */
    int fd = open(LOCK_PATH, O_RDONLY);
    if(fd >= 0){
        struct stat st;
        if(fstat(fd, &st) == 0 && st.st_dev == s_dev && st.st_ino == s_ino &&
           read_pid_fd(fd) == (int)getpid()){
            char tmp[sizeof LOCK_PATH + 64];
            int n = snprintf(tmp, sizeof tmp, "%s.release.%d",
                             LOCK_PATH, (int)getpid());
            /* Rename-then-remove: an atomic handoff, and no window where a
             * fresh lock created by a successor is deleted by us. */
            if(n > 0 && (size_t)n < sizeof tmp){
                if(rename(LOCK_PATH, tmp) == 0) (void)remove(tmp);
            } else {
                remove(LOCK_PATH);
            }
        }
        close(fd);
    }
    s_held = 0;
}
