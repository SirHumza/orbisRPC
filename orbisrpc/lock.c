/* lock.c - single-instance lockfile with heartbeat staleness.
 *
 * Atomic create (O_CREAT|O_EXCL) claims the lock; the holder rewrites the
 * file every few seconds (lock_heartbeat, called from the daemon's 1-second
 * sleep loop). A lock whose mtime is older than LOCK_STALE_S is abandoned.
 * No process-table walking and no signals: both are unreliable inside a
 * payload process and drifted across firmware versions. */
#include "lock.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <time.h>

static int s_held = 0;
static time_t s_last_touch = 0;

static void write_pid(int fd){
    char b[32];
    int n = snprintf(b, sizeof b, "%d\n", (int)getpid());
    if(n > 0) (void)!write(fd, b, (size_t)n);
}

static int read_pid(void){
    FILE *f = fopen(LOCK_PATH, "rb");
    if(!f) return 0;
    int pid = 0;
    if(fscanf(f, "%d", &pid) != 1) pid = 0;
    fclose(f);
    return pid;
}

int lock_is_stale(long age_s){
    return age_s < 0 || age_s >= LOCK_STALE_S;
}

int lock_acquire(void){
    s_held = 0;
    s_last_touch = 0;
    for(int attempt = 0; attempt < 2; attempt++){
        int fd = open(LOCK_PATH, O_CREAT|O_EXCL|O_WRONLY, 0644);
        if(fd >= 0){
            write_pid(fd);
            close(fd);
            s_held = 1;
            s_last_touch = time(NULL);
            return 0;
        }
        if(errno != EEXIST) return -1;
        struct stat st;
        if(stat(LOCK_PATH, &st) != 0){
            if(errno == ENOENT) continue; /* released between open and stat */
            return -1;
        }
        long age = (long)(time(NULL) - st.st_mtime);
        if(!lock_is_stale(age)) return 1; /* live peer: stand down */
        /* Stale. Re-check that the file we are about to remove is the same
         * inode we just judged dead, so a peer reclaiming the lock in the
         * meantime is not unlinked. */
        struct stat st2;
        if(stat(LOCK_PATH, &st2) == 0 && st2.st_ino == st.st_ino && st2.st_mtime == st.st_mtime)
            remove(LOCK_PATH);
    }
    return -1;
}

void lock_heartbeat(void){
    if(!s_held) return;
    time_t now = time(NULL);
    if(now >= s_last_touch && now - s_last_touch < LOCK_HEARTBEAT_S) return;
    int fd = open(LOCK_PATH, O_WRONLY|O_TRUNC);
    if(fd < 0) return;
    write_pid(fd);
    close(fd);
    s_last_touch = now;
}

void lock_release(void){
    if(!s_held) return;
    /* Only remove the lock if it still names us; never delete a successor's. */
    if(read_pid() == (int)getpid()) remove(LOCK_PATH);
    s_held = 0;
}
