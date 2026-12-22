#ifndef ORBISRPC_CONFIG_LOCK_H
#define ORBISRPC_CONFIG_LOCK_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <string.h>
#include <unistd.h>

/* Keep the sidecar inode across config renames; never unlink it on release. */
static inline int config_lock_acquire(const char *path){
    if(!path) return -1;
    char lock_path[512];
    int n = snprintf(lock_path, sizeof lock_path, "%s.lock", path);
    if(n < 0 || (size_t)n >= sizeof lock_path) return -1;
    int fd = open(lock_path, O_CREAT | O_RDWR, S_IRUSR | S_IWUSR);
    if(fd < 0) return -1;
    struct flock lock;
    memset(&lock, 0, sizeof lock);
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    /* Bounded acquisition: the daemon takes this lock from its 1-second
     * gateway loop, so a blocking F_SETLKW against a stuck external holder
     * would freeze heartbeats/presence. Poll non-blocking for up to ~2 s
     * and fail soft (callers keep last-good config / defaults). */
    for(int attempt = 0; attempt < 100; attempt++){
        if(fcntl(fd, F_SETLK, &lock) == 0) return fd;
        if(errno != EACCES && errno != EAGAIN && errno != EINTR){
            close(fd);
            return -1;
        }
        usleep(20000);
    }
    close(fd);
    return -1;
}

static inline void config_lock_release(int fd){
    if(fd < 0) return;
    struct flock lock;
    memset(&lock, 0, sizeof lock);
    lock.l_type = F_UNLCK;
    lock.l_whence = SEEK_SET;
    (void)fcntl(fd, F_SETLK, &lock);
    (void)close(fd);
}

#endif
