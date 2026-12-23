/* main.c - orbisRPC payload entry: detect game -> Discord presence.
 * Runs as a GoldHEN payload (BinLoader push) or standalone ELF. */
#include "daemon.h"
#include "supervise.h"
#include "log.h"
#include "notify.h"
#include <stddef.h>
#include <unistd.h>

int main(int argc, char **argv){
    log_init("/data/orbisRPC/log.txt");
    log_msg("orbisRPC payload boot");
    /* Fault isolation: a crash in the gateway loop runs the cleanup hook
     * and retries on clean state instead of dying. */
    supervise_set_crash_hook(daemon_crash_cleanup);
    supervise_set_stop_check(daemon_stop_requested);
    int rc = supervise_run(daemon_run);
    /* rc == 2: a verified self-update replaced both payload files and the
     * daemon already released its lock/session cleanly. Reload the new
     * payload via execv; try the path we were launched from first, then both
     * canonical payload names. If the loader refuses everything, exit cleanly
     * so the next launch picks up the updated file. */
    if(rc == 2){
        const char *cands[4];
        int n = 0;
        if(argc > 0 && argv && argv[0] && argv[0][0] && argv[0][0] == '/')
            cands[n++] = argv[0];
        cands[n++] = "/data/payloads/orbisRPC.elf";
        cands[n++] = "/data/payloads/orbisrpcooked";
        for(int i = 0; i < n; i++){
            char *av[] = { (char *)cands[i], NULL };
            (void)execv(cands[i], av);
        }
    }
    return rc == 2 ? 0 : rc;
}