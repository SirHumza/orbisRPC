/* status.c - see status.h. */
#include "status.h"
#include "jsonlite.h"
#include "fsutil.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

char *status_render_json(const status_info_t *st){
    if(!st) return NULL;
    jl_val_t *r = jl_new_object();
    if(!r) return NULL;
    jl_obj_set(r, "schema_version", jl_new_int(1));
    jl_obj_set(r, "build", jl_new_string(st->build));
    jl_obj_set(r, "connected", jl_new_bool(st->connected));
    jl_obj_set(r, "token_rejected", jl_new_bool(st->token_rejected));
    jl_obj_set(r, "auto_update", jl_new_bool(st->auto_update));
    jl_obj_set(r, "auto_update_install", jl_new_bool(st->auto_update_install));
    jl_obj_set(r, "posts", jl_new_number((double)st->posts));
    jl_obj_set(r, "reconnects", jl_new_number((double)st->reconnects));
    jl_obj_set(r, "failed_connects", jl_new_int(st->failed_connects));
    jl_obj_set(r, "uptime_s", jl_new_number((double)st->uptime_s));
    jl_obj_set(r, "current_title", jl_new_string(st->current_title));
    jl_obj_set(r, "current_name", jl_new_string(st->current_name));
    jl_obj_set(r, "session_started", jl_new_number((double)st->session_started));
    jl_obj_set(r, "token_hash", jl_new_string(st->token_hash));
    jl_obj_set(r, "update_state", jl_new_string(st->update_state));
    jl_obj_set(r, "last_error", jl_new_string(st->last_error));
    char *s = jl_stringify(r);
    jl_free(r);
    return s;
}

int status_write(const char *path, const status_info_t *st){
    if(!path || !path[0] || !st) return -1;
    char *json = status_render_json(st);
    if(!json) return -1;
    char tmp[160];
    int tl = snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if(tl <= 0 || (size_t)tl >= sizeof tmp){ free(json); return -1; }
    FILE *f = fopen(tmp, "wb");
    int ok = 0;
    if(f){
        size_t n = strlen(json);
        ok = (fwrite(json, 1, n, f) == n);
        if(fflush(f) != 0) ok = 0;
        if(fclose(f) != 0) ok = 0;
        if(ok && chmod(tmp, S_IRUSR | S_IWUSR) != 0) ok = 0;
        if(ok && orbis_fsync_path(tmp) != 0) ok = 0;
        if(ok && rename(tmp, path) != 0) ok = 0;
        if(!ok) remove(tmp);
    }
    free(json);
    return ok ? 0 : -1;
}
