/* b64.c - standard base64 encoder/decoder */
#include "b64.h"
#include <string.h>
static const char b64t[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
size_t b64_encode(const unsigned char *in, size_t len, char *out){
    size_t o=0, i;
    if(!out || (len && !in)) return 0;
    for(i=0;i<len;i+=3){
        unsigned char b0=in[i], b1=(i+1<len)?in[i+1]:0, b2=(i+2<len)?in[i+2]:0;
        unsigned v=((unsigned)b0<<16)|((unsigned)b1<<8)|b2;
        out[o++]=b64t[(v>>18)&0x3f];
        out[o++]=b64t[(v>>12)&0x3f];
        out[o++]=i+1<len?b64t[(v>>6)&0x3f]:'=';
        out[o++]=i+2<len?b64t[v&0x3f]:'=';
    }
    out[o]=0; /* NUL-terminate so callers can use it as a C string */
    return o;
}
static int b64v(unsigned char c){
    if(c>='A'&&c<='Z') return c-'A';
    if(c>='a'&&c<='z') return c-'a'+26;
    if(c>='0'&&c<='9') return c-'0'+52;
    if(c=='+'||c=='-') return 62;
    if(c=='/'||c=='_') return 63;
    return -1;
}
int b64_decode(const char *in, unsigned char *out, size_t cap){
    if(!in || !out) return -1;
    size_t len = strlen(in);
    if(len == 0 || (len & 3u) != 0) return -1;
    size_t o = 0;
    for(size_t i = 0; i < len; i += 4){
        int v0 = b64v((unsigned char)in[i]);
        int v1 = b64v((unsigned char)in[i+1]);
        if(v0 < 0 || v1 < 0) return -1;
        int pad2 = in[i+2] == '=';
        int pad3 = in[i+3] == '=';
        if(pad2 && !pad3) return -1;
        if((pad2 || pad3) && i + 4 != len) return -1;
        int v2 = pad2 ? 0 : b64v((unsigned char)in[i+2]);
        int v3 = pad3 ? 0 : b64v((unsigned char)in[i+3]);
        if(v2 < 0 || v3 < 0) return -1;
        unsigned val = ((unsigned)v0 << 18) | ((unsigned)v1 << 12) |
                       ((unsigned)v2 << 6) | (unsigned)v3;
        if(o >= cap) return -1;
        out[o++] = (unsigned char)(val >> 16);
        if(!pad2){
            if(o >= cap) return -1;
            out[o++] = (unsigned char)(val >> 8);
        }
        if(!pad3){
            if(o >= cap) return -1;
            out[o++] = (unsigned char)val;
        }
    }
    return (int)o;
}
