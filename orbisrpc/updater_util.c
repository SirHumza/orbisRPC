/* updater_util.c - host-testable updater logic: version compare, release
 * asset selection, ELF + SHA-256 verification. No sockets or filesystem. */
#include "updater.h"
#include "jsonlite.h"
#include <mbedtls/sha256.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>
#include <ctype.h>

int updater_cmp(const char *a, const char *b){
    unsigned av[4] = {0,0,0,0}, bv[4] = {0,0,0,0};
    if(a && (*a=='v'||*a=='V')) a++;
    if(b && (*b=='v'||*b=='V')) b++;
    for(int i = 0; i < 4; i++){
        char *ea = NULL, *eb = NULL;
        if(a && *a){ av[i] = (unsigned)strtoul(a, &ea, 10); a = ea; if(*a=='.') a++; }
        if(b && *b){ bv[i] = (unsigned)strtoul(b, &eb, 10); b = eb; if(*b=='.') b++; }
    }
    for(int i = 0; i < 4; i++){
        if(av[i] != bv[i]) return av[i] > bv[i] ? 1 : -1;
    }
    return 0;
}

static int hexval(char c){
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int updater_verify_elf(const void *data, size_t len,
                       unsigned long long expect_size, const char *digest){
    if(!data || !digest) return -1;
    if(expect_size && (unsigned long long)len != expect_size) return -1;
    /* payload ELF is ~1-3 MB; reject empty/tiny/absurd blobs */
    if(len < 256u * 1024u || len > 16u * 1024u * 1024u) return -1;
    const unsigned char *p = (const unsigned char *)data;
    if(p[0] != 0x7f || p[1] != 'E' || p[2] != 'L' || p[3] != 'F') return -1;
    if(p[4] != 2) return -1;                 /* ELF64 */
    if(p[5] != 1) return -1;                 /* little-endian */
    if(p[16] != 3 || p[17] != 0) return -1;  /* ET_DYN (payload) */
    if(p[18] != 62 || p[19] != 0) return -1; /* EM_X86_64 */
    const char *d = digest;
    if(!strncmp(d, "sha256:", 7)) d += 7;
    if(strlen(d) != 64) return -1;
    unsigned char want[32];
    for(int i = 0; i < 32; i++){
        int hi = hexval(d[2*i]), lo = hexval(d[2*i+1]);
        if(hi < 0 || lo < 0) return -1;
        want[i] = (unsigned char)((hi << 4) | lo);
    }
    unsigned char got[32];
    mbedtls_sha256((const unsigned char *)data, len, got, 0);
    if(memcmp(got, want, 32) != 0) return -1;
    return 0;
}

static int copy_val(char *dst, size_t cap, const jl_val_t *v){
    if(!dst || cap == 0) return 0;
    dst[0] = 0;
    if(!v || v->type != JL_STRING || !v->str || v->strlen == 0 ||
       v->strlen >= cap) return 0;
    memcpy(dst, v->str, v->strlen);
    dst[v->strlen] = 0;
    return 1;
}

int updater_pick_elf_asset(const char *json, size_t len, updater_release_t *out){
    if(!json || !out) return -1;
    memset(out, 0, sizeof *out);
    jl_val_t *r = jl_parse(json, len);
    if(!r || r->type != JL_OBJECT){ if(r) jl_free(r); return -1; }
    int rc = -1;
    if(!copy_val(out->tag, sizeof out->tag, jl_obj_get(r, "tag_name")) ||
       !out->tag[0]) goto done;
    const jl_val_t *assets = jl_obj_get(r, "assets");
    if(!assets || assets->type != JL_ARRAY) goto done;
    for(size_t i = 0; ; i++){
        const jl_val_t *a = jl_arr_at(assets, i);
        if(!a) break;
        if(a->type != JL_OBJECT) continue;
        const jl_val_t *nm = jl_obj_get(a, "name");
        if(!nm || nm->type != JL_STRING || !nm->str ||
           strcmp(nm->str, "orbisRPC.elf") != 0) continue;
        const jl_val_t *url = jl_obj_get(a, "browser_download_url");
        const jl_val_t *size = jl_obj_get(a, "size");
        const jl_val_t *dig = jl_obj_get(a, "digest");
        if(!url || url->type != JL_STRING || !url->str) continue;
        if(strncmp(url->str, "https://github.com/", 19) != 0) continue;
        if(strlen(url->str) >= sizeof out->url) continue;
        if(!size || size->type != JL_NUMBER || size->num < 262144.0 ||
           size->num > 16.0 * 1024.0 * 1024.0) continue;
        if(!dig || dig->type != JL_STRING || !dig->str ||
           strncmp(dig->str, "sha256:", 7) != 0 || strlen(dig->str) != 71)
            continue;
        int hexok = 1;
        for(int k = 7; k < 71; k++)
            if(hexval(dig->str[k]) < 0){ hexok = 0; break; }
        if(!hexok) continue;
        strcpy(out->url, url->str);
        strcpy(out->digest, dig->str);
        out->size = (unsigned long long)size->num;
        rc = 0;
        break;
    }
done:
    jl_free(r);
    return rc;
}
