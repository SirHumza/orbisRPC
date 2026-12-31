/* stats.c - see stats.h. */
#include "stats.h"
#include "jsonlite.h"
#include "fsutil.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>

void stats_init(stats_t *s){
    if(s) memset(s, 0, sizeof *s);
}

int stats_parse_line(const char *line, size_t len, char *id, size_t id_cap,
                     char *name, size_t name_cap, uint64_t *seconds){
    if(!line || !id || id_cap == 0 || !name || name_cap == 0 || !seconds)
        return -1;
    id[0] = 0; name[0] = 0; *seconds = 0;
    while(len > 0 && (line[len-1] == '\n' || line[len-1] == '\r' ||
                      line[len-1] == ' ' || line[len-1] == '\t')) len--;
    size_t p = 0;
    while(p < len && (line[p] == ' ' || line[p] == '\t')) p++;
    if(p >= len) return -1;
    size_t id_start = p;
    while(p < len && line[p] != ' ' && line[p] != '\t') p++;
    size_t id_len = p - id_start;
    if(id_len == 0 || id_len >= id_cap) return -1;
    memcpy(id, line + id_start, id_len);
    id[id_len] = 0;
    while(p < len && (line[p] == ' ' || line[p] == '\t')) p++;
    /* seconds is the last whitespace-separated token */
    size_t end = len;
    size_t sec_start = end;
    while(sec_start > p && line[sec_start-1] != ' ' && line[sec_start-1] != '\t')
        sec_start--;
    if(sec_start <= p || sec_start >= end) return -1;
    uint64_t sec = 0;
    for(size_t i = sec_start; i < end; i++){
        if(line[i] < '0' || line[i] > '9') return -1;
        if(sec > (UINT64_MAX - (uint64_t)(line[i]-'0')) / 10) return -1;
        sec = sec * 10 + (uint64_t)(line[i] - '0');
    }
    /* name sits between the id and the seconds token */
    size_t name_start = p;
    size_t name_end = sec_start;
    while(name_end > name_start && (line[name_end-1] == ' ' || line[name_end-1] == '\t'))
        name_end--;
    size_t n = name_end > name_start ? name_end - name_start : 0;
    if(n >= name_cap) n = name_cap - 1;
    if(n) memcpy(name, line + name_start, n);
    name[n] = 0;
    if(!name[0]) snprintf(name, name_cap, "?");
    *seconds = sec;
    return 0;
}

void stats_add(stats_t *s, const char *id, const char *name, uint64_t seconds){
    if(!s || !id || !id[0]) return;
    if(!name || !name[0]) name = "?";
    s->total_seconds += seconds;
    s->sessions++;
    snprintf(s->last_id, sizeof s->last_id, "%s", id);
    snprintf(s->last_name, sizeof s->last_name, "%s", name);
    s->last_seconds = seconds;
    s->have_last = 1;
    for(int i = 0; i < s->n_titles; i++){
        if(!strcmp(s->titles[i].id, id)){
            s->titles[i].seconds += seconds;
            s->titles[i].sessions++;
            snprintf(s->titles[i].name, sizeof s->titles[i].name, "%s", name);
            goto sort;
        }
    }
    if(s->n_titles < STATS_TOPS){
        stats_title_t *t = &s->titles[s->n_titles++];
        snprintf(t->id, sizeof t->id, "%s", id);
        snprintf(t->name, sizeof t->name, "%s", name);
        t->seconds = seconds;
        t->sessions = 1;
    } else {
        /* full: replace the smallest title if this one is already larger */
        int min = 0;
        for(int i = 1; i < s->n_titles; i++)
            if(s->titles[i].seconds < s->titles[min].seconds) min = i;
        if(seconds > s->titles[min].seconds){
            stats_title_t *t = &s->titles[min];
            snprintf(t->id, sizeof t->id, "%s", id);
            snprintf(t->name, sizeof t->name, "%s", name);
            t->seconds = seconds;
            t->sessions = 1;
        }
    }
sort:
    /* keep the top list descending by total seconds */
    for(int i = 1; i < s->n_titles; i++){
        stats_title_t key = s->titles[i];
        int j = i - 1;
        while(j >= 0 && s->titles[j].seconds < key.seconds){
            s->titles[j+1] = s->titles[j];
            j--;
        }
        s->titles[j+1] = key;
    }
}

int stats_parse_body(stats_t *s, const char *buf, size_t len){
    if(!s || !buf) return 0;
    int accepted = 0;
    size_t p = 0;
    while(p < len){
        size_t start = p;
        while(p < len && buf[p] != '\n') p++;
        size_t ll = p - start;
        if(p < len) p++;
        char id[STATS_ID_CAP], name[STATS_NAME_CAP];
        uint64_t sec = 0;
        if(stats_parse_line(buf + start, ll, id, sizeof id, name, sizeof name, &sec) == 0){
            stats_add(s, id, name, sec);
            accepted++;
        }
    }
    return accepted;
}

char *stats_render_json(const stats_t *s){
    if(!s) return NULL;
    jl_val_t *r = jl_new_object();
    if(!r) return NULL;
    jl_obj_set(r, "schema_version", jl_new_int(1));
    jl_obj_set(r, "total_seconds", jl_new_number((double)s->total_seconds));
    jl_obj_set(r, "sessions", jl_new_number((double)s->sessions));
    jl_val_t *arr = jl_new_array();
    for(int i = 0; i < s->n_titles && arr; i++){
        jl_val_t *t = jl_new_object();
        if(!t) continue;
        jl_obj_set(t, "id", jl_new_string(s->titles[i].id));
        jl_obj_set(t, "name", jl_new_string(s->titles[i].name));
        jl_obj_set(t, "seconds", jl_new_number((double)s->titles[i].seconds));
        jl_obj_set(t, "sessions", jl_new_number((double)s->titles[i].sessions));
        jl_arr_push(arr, t);
    }
    jl_obj_set(r, "titles", arr);
    jl_val_t *last = jl_new_object();
    if(last){
        if(s->have_last){
            jl_obj_set(last, "id", jl_new_string(s->last_id));
            jl_obj_set(last, "name", jl_new_string(s->last_name));
            jl_obj_set(last, "seconds", jl_new_number((double)s->last_seconds));
        }
        jl_obj_set(r, "last", last);
    }
    char *out = jl_stringify(r);
    jl_free(r);
    return out;
}

static void stats_read_into(stats_t *s, const char *path){
    FILE *f = fopen(path, "rb");
    if(!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if(sz <= 0 || sz > 4*1024*1024){ fclose(f); return; }
    char *buf = (char *)malloc((size_t)sz + 1);
    if(!buf){ fclose(f); return; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if(n > 0){
        buf[n] = 0;
        stats_parse_body(s, buf, n);
    }
    free(buf);
}

int stats_write(const char *path){
    if(!path || !path[0]) return -1;
    stats_t st;
    stats_init(&st);
    stats_read_into(&st, STATS_PREV);
    stats_read_into(&st, STATS_LOG);
    char *json = stats_render_json(&st);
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
        if(ok && orbis_fsync_path(tmp) != 0) ok = 0;
        if(ok && rename(tmp, path) != 0) ok = 0;
        if(!ok) remove(tmp);
    }
    free(json);
    return ok ? 0 : -1;
}
