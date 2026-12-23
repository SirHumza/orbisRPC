/* lock.h - single-instance pid lockfile with heartbeat staleness. */
#ifndef ORBISRPC_LOCK_H
#define ORBISRPC_LOCK_H
#ifndef LOCK_PATH
#define LOCK_PATH "/data/orbisRPC/daemon.lock"
#endif
/* A lock not refreshed for this many seconds is abandoned. */
#define LOCK_STALE_S 60
/* Rewrite at most this often from lock_heartbeat(). */
#define LOCK_HEARTBEAT_S 5
/* 0 acquired, 1 live peer holds it (stand down), -1 error/retry. */
int lock_acquire(void);
/* Refresh the lock mtime; no-op when not held or within LOCK_HEARTBEAT_S.
 * Marks the lock lost if a successor has taken over. */
void lock_heartbeat(void);
/* 1 while this process still owns the lock. */
int lock_is_held(void);
void lock_release(void);
/* Pure predicate for tests: 1 when a lock of `age_s` seconds is stale. */
int lock_is_stale(long age_s);
#endif
