/* sfo.c - PARAM.SFO TITLE extractor (bounds-checked) + appmeta reader. */
#include "sfo.h"
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;      /* 0x46535000 ("\0PSF" little-endian) */
    uint32_t version;    /* usually 0x0201 */
    uint32_t key_off;
    uint32_t data_off;
    uint32_t count;
} sfo_hdr_t;
typedef struct {
    uint16_t key_off;
    uint16_t fmt;        /* 0x0004 = utf8 string (null-padded), 0x0404 = uint32 */
    uint32_t len;        /* used bytes (incl. null for strings) */
    uint32_t max_len;
    uint32_t data_off;   /* relative to data_off base */
} sfo_entry_t;
#pragma pack(pop)

int sfo_title(const unsigned char *buf, size_t n, char *out, size_t cap){
    if(!buf || !out || cap == 0) return -1;
    out[0] = 0;
    if(n < sizeof(sfo_hdr_t)) return -1;
    const sfo_hdr_t *h = (const sfo_hdr_t *)buf;
    if(h->magic != 0x46535000u) return -1;
    if(h->count == 0 || h->count > 256) return -1;
    if(h->key_off >= n || h->data_off >= n) return -1;
    if(sizeof(sfo_hdr_t) + (size_t)h->count * sizeof(sfo_entry_t) > n) return -1;
    const sfo_entry_t *e = (const sfo_entry_t *)(buf + sizeof(sfo_hdr_t));
    for(uint32_t i = 0; i < h->count; i++){
        size_t ko = (size_t)h->key_off + e[i].key_off;
        if(ko >= n) continue;
        size_t kmax = n - ko;
        size_t klen = 0;
        while(klen < kmax && buf[ko + klen]) klen++;
        if(klen >= kmax) continue; /* unterminated key: malformed */
        const char *key = (const char *)(buf + ko);
        int is_title = (!strcmp(key, "TITLE") ||
            (klen == 8 && !memcmp(key, "TITLE_", 6)));
        if(!is_title) continue;
        if(e[i].fmt != 0x0004 && e[i].fmt != 0x0204) continue;
        size_t dlen = e[i].len;
        if(dlen == 0 || dlen > 256) continue;
        size_t doff = (size_t)h->data_off + e[i].data_off;
        if(doff + dlen > n) continue;
        size_t ci = 0;
        for(size_t k = 0; k < dlen && ci < cap - 1; k++){
            unsigned char c = buf[doff + k];
            if(c == 0) break;
            if(c < 0x20 && c != 0x20) break;
            out[ci++] = (char)c;
        }
        out[ci] = 0;
        if(ci > 1) return 0;
        out[0] = 0;
    }
    return -1;
}

static int valid_tid(const char *t){
    if(!t) return 0;
    for(size_t i = 0; i < 9; i++){
        char c = t[i];
        if(!c) return 0;
        if(!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return 0;
    }
    return t[9] == 0;
}

static int title_from_file(const char *path, char *out, size_t cap){
    FILE *f = fopen(path, "rb");
    if(!f) return -1;
    unsigned char buf[16384];
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    if(n == 0) return -1;
    return sfo_title(buf, n, out, cap);
}

int sfo_appmeta_title(const char *title_id, char *out, size_t cap){
    if(!out || cap == 0) return -1;
    out[0] = 0;
    if(!valid_tid(title_id)) return -1;
    char path[128];
    static const char *const roots[] = {
        "/system_data/priv/appmeta", "/user/appmeta",
    };
    for(size_t i = 0; i < sizeof roots / sizeof roots[0]; i++){
        int n = snprintf(path, sizeof path, "%s/%s/param.sfo", roots[i], title_id);
        if(n <= 0 || (size_t)n >= sizeof path) continue;
        if(title_from_file(path, out, cap) == 0) return 0;
    }
    return -1;
}
