/* template.c - see template.h. Pure, host-testable. */
#include "template.h"
#include <string.h>

static const char *var_lookup(const char *key, size_t klen,
                              const template_vars_t *v){
    static const struct { const char *name; size_t off; } map[] = {
        { "name",      offsetof(template_vars_t, name) },
        { "cusacode",  offsetof(template_vars_t, title_id) },
        { "titleid",   offsetof(template_vars_t, title_id) },
        { "firmware",  offsetof(template_vars_t, firmware) },
        { "fwversion", offsetof(template_vars_t, firmware) },
        { "version",   offsetof(template_vars_t, version) },
        { "platform",  offsetof(template_vars_t, platform) },
    };
    if(!v) return "";
    for(size_t i = 0; i < sizeof map / sizeof map[0]; i++){
        if(strlen(map[i].name) == klen &&
           !memcmp(map[i].name, key, klen)){
            const char *const *slot = (const char *const *)((const char *)v + map[i].off);
            return *slot ? *slot : "";
        }
    }
    return NULL;
}

size_t template_expand(const char *tmpl, const template_vars_t *vars,
                       char *out, size_t cap){
    if(!out || cap == 0) return 0;
    out[0] = 0;
    if(!tmpl) return 0;
    size_t o = 0;
    for(size_t i = 0; tmpl[i]; ){
        if(tmpl[i] == '%'){
            const char *end = strchr(tmpl + i + 1, '%');
            if(end){
                size_t klen = (size_t)(end - (tmpl + i + 1));
                const char *val = var_lookup(tmpl + i + 1, klen, vars);
                if(val){
                    size_t vlen = strlen(val);
                    if(o + vlen >= cap) vlen = cap - 1 - o;
                    if(vlen){
                        memcpy(out + o, val, vlen);
                        o += vlen;
                    }
                    i = (size_t)(end - tmpl) + 1;
                    continue;
                }
            }
        }
        if(o + 1 < cap) out[o++] = tmpl[i];
        i++;
    }
    out[o] = 0;
    return o;
}
