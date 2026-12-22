/* Compile actual daemon control-flow with a simulated clock and sleep, and
 * retain only the functions called by this fixture. No sockets or console. */
#include <assert.h>
#define cfg_disable_poll observed_poll
#define orbis_mono_s fake_now
#define sleep fake_sleep
#include "../orbisrpc/daemon.c"
#undef cfg_disable_poll
#undef orbis_mono_s
#undef sleep

int cfg_disable_poll(const char *, int64_t, int64_t *);

static const char *path;
static int64_t now;
static int slept;

int64_t fake_now(void){ return now; }
void log_msg(const char *fmt, ...){ (void)fmt; }

static void config_write(int enabled){
    FILE *f = fopen(path, "wb");
    assert(f && fprintf(f, "{\"enabled\":%s}", enabled ? "true" : "false") > 0);
    assert(fclose(f) == 0);
}

unsigned int fake_sleep(unsigned int sec){
    ++slept;
    now += sec;
    if(slept == 2) config_write(0);
    return 0;
}

int observed_poll(const char *unused, int64_t t, int64_t *next){
    (void)unused;
    return cfg_disable_poll(path, t, next);
}

int main(int argc, char **argv){
    assert(argc == 2);
    path = argv[1];
    now = 100;
    config_write(1);
    assert(sleep_stop(600) == 1 && slept == 5 && s_stop);
    puts("PASS: live switch aborts disconnected 600-second backoff at first due check");
    s_stop = 0;
    s_disable_next_check = 0;
    now = 200;
    config_write(1);
    assert(stop_if_config_disabled() == 0);
    config_write(0);
    now = 243;
    assert(stop_if_config_disabled() == 1 && s_stop);
    puts("PASS: first resumed control point catches disable after synthetic blocking call");
    return 0;
}
