/* main.c - orbisRPC payload entry: detect game -> Discord presence.
 * Runs as a GoldHEN payload (BinLoader push) or standalone ELF. */
#include "daemon.h"
#include "supervise.h"
#include "log.h"
#include "notify.h"
#include <stddef.h>
#include <unistd.h>

int main(int argc, char **argv){
    (void)argc;(void)argv;
    log_init("/data/orbisRPC/log.txt");
    log_msg("orbisRPC payload boot");
    notify_once_boot("boot", "orbisRPC loaded");
    /* Fault isolation: a crash in the gateway loop runs the cleanup hook
     * and retries on clean state instead of dying. */
    supervise_set_crash_hook(daemon_crash_cleanup);
    int rc = supervise_run(daemon_run);
    /* rc == 2: a verified self-update replaced both payload files and the
     * daemon already released its lock/session cleanly. Reload the new
     * payload via execv; if the loader refuses, exit cleanly so the next
     * launch picks up the updated file. */
    if(rc == 2){
        char *argv2[] = { "/data/payloads/orbisrpcooked", NULL };
        (void)execv(argv2[0], argv2);
    }
    return rc == 2 ? 0 : rc;
}