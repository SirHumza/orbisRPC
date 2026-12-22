/* Compile the daemon's liveness decision with a synthetic process census.
 * This test never opens or changes a lockfile. */
#include <assert.h>
#include "../orbisrpc/lock.c"

static int fail_stage;
static unsigned char table[128];

int sysctl(const int *name, unsigned int namelen, void *old, size_t *oldlen,
           const void *new_value, size_t newlen){
    (void)name;
    (void)namelen;
    (void)new_value;
    (void)newlen;
    if(fail_stage == (old ? 2 : 1)){ errno = EIO; return -1; }
    if(old){
        assert(*oldlen >= sizeof table);
        memcpy(old, table, sizeof table);
    }
    *oldlen = sizeof table;
    return 0;
}

static void add_record(size_t at, int pid){
    int len = 64;
    memcpy(table + at, &len, sizeof len);
    memcpy(table + at + 8, &pid, sizeof pid);
    memcpy(table + at + 24, "Payload", sizeof "Payload");
}

int main(void){
    int owner = (int)getpid() + 9012;
    add_record(0, owner - 100);
    add_record(64, owner);
    assert(pid_live(owner));
    assert(!pid_live(owner + 100));
    fail_stage = 1;
    assert(pid_live(owner));
    fail_stage = 2;
    assert(pid_live(owner));
    assert(!pid_live(0) && !pid_live((int)getpid()));
    puts("lock census tests passed");
    return 0;
}
