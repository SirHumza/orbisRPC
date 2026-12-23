/* fsutil.h - filesystem helpers safe on PS4 (fileno() is unusable there). */
#ifndef FSUTIL_H
#define FSUTIL_H

#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

/* fsync() a path via a fresh low-level fd. Returns 0 on success, -1 on error.
 * PS4's stdio fileno() returns a bogus negative value, so never fsync a FILE*
 * through fileno(); reopen the path instead. Header-inline because every save
 * path needs it and the safety tests link storage units without compat.c. */
static inline int orbis_fsync_path(const char *path){
    if(!path || !path[0]) return -1;
    int fd = open(path, O_WRONLY | O_APPEND);
    if(fd < 0) fd = open(path, O_RDONLY);
    if(fd < 0) return -1;
    int rc = fsync(fd);
    int e = errno;
    close(fd);
    /* Filesystems that do not implement fsync (or reject it for a stream)
     * still have the data after fflush/close. Treating that as a failed save
     * discarded the user's config/session on those consoles. */
    if(rc != 0 && (e == EINVAL || e == ENOTSUP || e == ENOSYS ||
                   e == EOPNOTSUPP)) return 0;
    errno = e;
    return rc;
}

#endif
