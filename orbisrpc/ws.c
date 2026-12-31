/* ws.c - WebSocket client over SceNet + mbedTLS TLS.
 * Non-blocking friendly: tls_read() returns 0 when no data is pending, and
 * the receive buffer grows for large server frames (user-account READY
 * payloads are big); frames beyond WS_RBUF_MAX are drained and skipped.
 * All client->server frames are masked per RFC 6455 5.3, control frames too.
 */
#include "ws.h"
#include "ws_frame.h"
#include "clock.h"
#include "tls.h"
#include "log.h"
#include "netresolve.h"
#ifdef ORBISRPC_SDK_PAYLOAD
/* Payload-SDK build: plain BSD sockets, no Sony modules. getaddrinfo
 * replaces the kernel resolver; nothing needs initializing. */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#else
#include <fcntl.h>
#include <orbis/Net.h>
#include <orbis/Sysmodule.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#endif
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>
#include <sys/time.h>

#ifndef SOL_SOCKET
#define SOL_SOCKET 0xffff
#endif
#ifndef SO_NBIO
#define SO_NBIO 0x2000
#endif

static int s_net_ready = 0;
#ifndef ORBISRPC_SDK_PAYLOAD
static int s_net_mem = 0;
#endif

static int net_ensure(void){
    if(s_net_ready) return 0;
#ifdef ORBISRPC_SDK_PAYLOAD
    /* BSD sockets need no init. */
    s_net_ready = 1;
    return 0;
#else
    uint32_t ur = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET);
    if((int)ur < 0){ log_msg("load NET fail %d", (int)ur); return -1; }
    if(sceNetInit() < 0){ log_msg("sceNetInit fail"); return -2; }
    s_net_mem = (int)sceNetPoolCreate("orbisrpcNet", 128*1024, 0);
    if(s_net_mem < 0){ log_msg("net pool fail %d", s_net_mem); return -3; }
    /* NOTE: deliberately NO sceNetCtlInit here — this runs inside a game
     * process, and initializing app-level NetCtl state under a live game is
     * a crash recipe. The kernel resolver works fine with just the pool. */
    s_net_ready = 1;
    return 0;
#endif
}

/* Write exactly n bytes of plaintext through the TLS engine. */
static int ws_send_all(ws_t *w, const unsigned char *data, size_t n){
    return tls_write((tls_ctx_t*)w->tls, data, n) < 0 ? -1 : (int)n;
}

static void next_mask(unsigned char mk[4]){
    /* RFC 6455 masking key: fresh bytes from /dev/urandom (the same strong
     * source as TLS). The LCG below is a last-resort fallback for a
     * console with no urandom at all; masking is obfuscation, not secrecy,
     * but there is no reason to use a predictable key when OS randomness
     * exists. */
    int fd = open("/dev/urandom", O_RDONLY);
    if(fd >= 0){
        size_t got = 0;
        while(got < 4){
            long r = read(fd, (char *)mk + got, 4 - got);
            if(r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
        if(got == 4) return;
    }
    static uint32_t mk_seed;
    if(!mk_seed) mk_seed = (uint32_t)orbis_mono_s() ^ 0x9e3779b9u ^ (uint32_t)(uintptr_t)&mk_seed;
    mk_seed = mk_seed*1664525u + 1013904223u;
    mk[0]=(unsigned char)(mk_seed&0xff);       mk[1]=(unsigned char)((mk_seed>>8)&0xff);
    mk[2]=(unsigned char)((mk_seed>>16)&0xff); mk[3]=(unsigned char)((mk_seed>>24)&0xff);
}

int ws_connect(ws_t *w, const char *host, int port, const char *resource, const char *key){
    return ws_connect_ex(w, host, port, resource, key, NULL, NULL, NULL, NULL);
}

int ws_connect_ex(ws_t *w, const char *host, int port, const char *resource,
                  const char *key, const char *user_agent,
                  const char *sec_ch_ua, const char *accept_language,
                  const char *sec_ch_platform){
    memset(w,0,sizeof(*w));
    w->fd = -1;
    w->sock = -1;
    w->rcap = WS_RBUF_MIN;
    w->rbuf = (unsigned char*)malloc(w->rcap);
    if(!w->rbuf){ log_msg("ws: rbuf alloc fail"); return -1; }
    if(net_ensure()<0) goto fail;
#ifdef ORBISRPC_SDK_PAYLOAD
    {
        int fd = -1;
        tls_ctx_t *tls = NULL;
        if(netresolve_tls_connect(host, port, 5, 15, 1, &tls, &fd) != 0){
            log_msg("ws connect fail -9");
            goto fail;
        }
        w->fd = fd;
        w->sock = fd;
        w->tls = tls;
        w->nb = 1;
    }
#else
    /* memid = our net pool: passing 0 here fails with EBADF (0x80410109).
     * If pool creation failed, skip DNS and only allow IP literals. */
    int32_t rid = -1;
    OrbisNetInAddr in; memset(&in,0,sizeof in);
    int resolved = 0;
    if(s_net_mem < 0){
        log_msg("net pool invalid; skipping resolver");
    }else{
    rid = sceNetResolverCreate("orbisrpcR", s_net_mem, 0);
    if(rid < 0){
        log_msg("resolver create fail %d", rid);
    }else{
        int32_t rr = sceNetResolverStartNtoa(rid, host, &in, 5000000, 3, 0);
        if(rr < 0) log_msg("resolver %s err %d", host, rr);
        sceNetResolverDestroy(rid);
        resolved = (rr >= 0);
    }
    }
    if(!resolved){
        struct in_addr ia = { .s_addr = inet_addr(host) };
        if(ia.s_addr == 0xffffffff){ log_msg("resolve fail: %s", host); goto fail; }
        in.s_addr = ia.s_addr;
    }
    int32_t fd = sceNetSocket("orbisrpcWs", ORBIS_NET_AF_INET, ORBIS_NET_SOCK_STREAM, 0);
    if(fd < 0){ log_msg("socket fail %d",fd); goto fail; }
    w->fd = fd; w->sock = fd;
    /* Pack port + IPv4 into sa_data. The resolver's OrbisNetInAddr already
     * stores the octets in wire-memory order, so copy the 4 bytes VERBATIM
     * (any >>24-style arithmetic reverses the IP — v2 dialed mirrored IPs). */
    unsigned char ipb[4];
    memcpy(ipb, &in.s_addr, 4);
    OrbisNetSockaddr sa; memset(&sa,0,sizeof sa);
    sa.len       = (uint8_t)sizeof sa;
    sa.sa_family = (OrbisNetSaFamily_t)ORBIS_NET_AF_INET;
    sa.sa_data[0] = (char)((port >> 8) & 0xff);
    sa.sa_data[1] = (char)(port & 0xff);
    sa.sa_data[2] = (char)ipb[0];
    sa.sa_data[3] = (char)ipb[1];
    sa.sa_data[4] = (char)ipb[2];
    sa.sa_data[5] = (char)ipb[3];
    log_msg("dial %s -> %u.%u.%u.%u:%d", host,
            (unsigned char)sa.sa_data[2], (unsigned char)sa.sa_data[3],
            (unsigned char)sa.sa_data[4], (unsigned char)sa.sa_data[5], port);
    /* Bound the blocking connect: 10s send timeout so a dead route can't
     * hang the daemon thread forever. */
    {
        struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
        sceNetSetsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    }
    if(sceNetConnect(fd, &sa, sizeof sa) < 0){
        log_msg("connect fail (syscall) to %s:%d", host, port);
        goto fail;
    }
    {
        struct timeval tv0 = { .tv_sec = 0, .tv_usec = 0 };
        sceNetSetsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv0, sizeof tv0);
    }
    int on = 1;
    sceNetSetsockopt(fd, SOL_SOCKET, SO_NBIO, &on, sizeof on);
    w->nb = 1;
    log_msg("tcp established");
#endif
    /* TLS handshake over the established connection (mbedTLS, no external
     * module needed). Socket is NBIO; tls_start pumps it with a deadline.
     * SDK builds already completed TCP+TLS via netresolve_tls_connect. */
#ifndef ORBISRPC_SDK_PAYLOAD
    w->tls = tls_start(fd, host);
    if(!w->tls){ goto fail; }
#endif
    /* HTTP Upgrade handshake. Discord ties the token to its browser
     * identity; the WebSocket upgrade must present the same UA, client
     * hints, locale and fetch metadata as IDENTIFY/REST. Do NOT advertise
     * permessage-deflate: the frame parser reads raw text frames, and a
     * negotiated extension would make the gateway compress them. */
    const char *ua = (user_agent && user_agent[0]) ? user_agent :
        "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/150.0.0.0 Safari/537.36";
    const char *lang = (accept_language && accept_language[0])
        ? accept_language : "en-GB,en;q=0.9";
    const char *platform = (sec_ch_platform && sec_ch_platform[0])
        ? sec_ch_platform : "macOS";
    char ch_hdr[512] = "";
    if(sec_ch_ua && sec_ch_ua[0]){
        int cn = snprintf(ch_hdr, sizeof ch_hdr,
            "Sec-Ch-Ua: %s\r\nSec-Ch-Ua-Mobile: ?0\r\n"
            "Sec-Ch-Ua-Platform: \"%s\"\r\n",
            sec_ch_ua, platform);
        if(cn < 0 || (size_t)cn >= sizeof ch_hdr){
            log_msg("ws: identity client hints too long");
            goto fail;
        }
    }
    char lang_hdr[192] = "";
    {
        int ln = snprintf(lang_hdr, sizeof lang_hdr,
                          "Accept-Language: %s\r\n", lang);
        if(ln < 0 || (size_t)ln >= sizeof lang_hdr){
            log_msg("ws: identity language too long");
            goto fail;
        }
    }
    char req[1792]; int n=snprintf(req,sizeof req,
        "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: Upgrade\r\n"
        "Pragma: no-cache\r\nCache-Control: no-cache\r\n"
        "User-Agent: %s\r\n"
        "%s"
        "Upgrade: websocket\r\nOrigin: https://discord.com\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "%s"
        "Sec-Fetch-Dest: websocket\r\nSec-Fetch-Mode: websocket\r\n"
        "Sec-Fetch-Site: same-origin\r\n"
        "Sec-WebSocket-Key: %s\r\n\r\n",
        resource?resource:"/", host, ua, ch_hdr, lang_hdr, key);
    if(n < 0 || (size_t)n >= sizeof req){
        log_msg("ws: handshake request too long");
        goto fail;
    }
    if(ws_send_all(w, (const unsigned char*)req, (size_t)n) < 0){ log_msg("hs write fail"); goto fail; }
    log_msg("hs request sent (%dB)", n);
    /* Read response headers; bytes past "\r\n\r\n" are the first websocket
     * frame (usually HELLO arriving early) and MUST be kept, not dropped. */
    char hdr[2048]; int hlen=0, rd; int64_t t0=orbis_mono_s();
    int header_end = -1;
    extern int daemon_stop_requested(void) __attribute__((weak));
    while(hlen<(int)sizeof hdr-1){
        if(daemon_stop_requested && daemon_stop_requested()){ log_msg("ws: hs aborted (stop)"); goto fail; }
        rd = tls_read(w->tls, hdr+hlen, sizeof hdr-1-(size_t)hlen);
        if(rd>0){
            hlen+=rd; hdr[hlen]=0;
            for(int i=3; i<hlen; i++){
                if(hdr[i-3]=='\r' && hdr[i-2]=='\n' && hdr[i-1]=='\r' && hdr[i]=='\n'){
                    header_end = i + 1;
                    break;
                }
            }
            if(header_end >= 0) break;
            continue;
        }
        if(rd==0){
            if(orbis_mono_s()-t0 > 10){ log_msg("hs timeout (got %dB)", hlen); goto fail; }
            usleep(20000); continue;
        }
        log_msg("hs read fail (got %dB)", hlen);
        goto fail;
    }
    if(header_end < 0 || hlen < 12 || strncmp(hdr,"HTTP/1.1 101 ",12)!=0){ log_msg("no 101: %.40s", hdr); goto fail; }
    w->connected = 1;
    if(header_end < hlen){
        const char *body = hdr + header_end;
        size_t bl = (size_t)(hdr+hlen-body);
        if(bl > w->rcap) bl = w->rcap;
        if(bl){ memcpy(w->rbuf, body, bl); w->rlen = bl; }
    }
    log_msg("ws: connected (handshake ok)");
    return 0;
fail:
#ifdef ORBISRPC_SDK_PAYLOAD
    /* Handshake failed above the TCP/TLS candidate loop: rotate away from
     * the edge that accepted TLS but not the WebSocket upgrade. */
    netresolve_invalidate(host);
#endif
    if(w->tls){
        tls_free((tls_ctx_t*)w->tls); w->tls=NULL; /* closes w->fd */
    } else {
#ifdef ORBISRPC_SDK_PAYLOAD
        if(w->fd >= 0) close(w->fd);
#else
        if(w->fd >= 0)  sceNetSocketClose(w->fd);
#endif
    }
    if(w->rbuf) memset(w->rbuf, 0, w->rcap);
    free(w->rbuf); w->rbuf=NULL; w->rcap=0;
    memset(w->rotated_token, 0, sizeof w->rotated_token);
    memset(w->rotated_qos, 0, sizeof w->rotated_qos);
    memset(&w->env, 0, sizeof w->env);
    ws_frag_reset(&w->fragments);
    w->connected=0; w->tls=NULL; w->fd=-1; w->sock=-1;
    return -9;
}

int ws_send_text(ws_t *w, const char *msg, size_t len){
    if(!w || !w->connected || (!msg && len)) return -1;
    if(len > 32768){ log_msg("ws frame too big (%zu); refusing", len); return -1; }
    unsigned char mk[4]; next_mask(mk);
    unsigned char hdr[14]; size_t f=0;
    hdr[f++]=0x81; /* FIN | text */
    if(len<126){ hdr[f++]=(unsigned char)(0x80|len); }
    else { hdr[f++]=0x80|126; hdr[f++]=(unsigned char)((len>>8)&0xff); hdr[f++]=(unsigned char)(len&0xff); }
    memcpy(hdr+f, mk, 4); f+=4;
    /* Small frames (heartbeats, presence) avoid malloc churn in long sessions */
    unsigned char stack[1024];
    unsigned char *buf = stack;
    int use_heap = (f + len > sizeof stack);
    if(use_heap){
        buf = (unsigned char*)malloc(f+len);
        if(!buf) return -1;
    }
    memcpy(buf,hdr,f);
    for(size_t i=0;i<len;i++) buf[f+i]=(unsigned char)msg[i]^mk[i%4];
    int r = ws_send_all(w, buf, f+len);
    if(use_heap) free(buf);
    return r<0?-1:r;
}

/* RFC 6455: client control frames (close/ping/pong) are masked too. */
static int ws_send_control(ws_t *w, unsigned char op,
                           const unsigned char *payload, size_t len){
    if(!w || !w->connected || (!payload && len) || len > 125) return -1;
    unsigned char mk[4]; next_mask(mk);
    unsigned char f[131];
    size_t n = ws_control_frame_encode(op, payload, len, mk, f, sizeof f);
    if(!n) return -1;
    return ws_send_all(w, f, n);
}

/* RFC 6455 requires the PONG Application data to echo the PING payload. */
int ws_pong(ws_t *w, const unsigned char *payload, size_t len){
    return ws_send_control(w, 0xA, payload, len);
}

/* Peek at the pending frame header without consuming. 1 = full header ready. */
static int peek_frame(ws_t *w, size_t *hdr_out, uint64_t *plen_out){
    size_t avail = w->rlen - w->rpos;
    const unsigned char *b = w->rbuf + w->rpos;
    if(avail < 2) return 0;
    size_t plen = b[1]&0x7f, hdr = 2;
    if(plen==126){
        if(avail < 4) return 0;
        plen = (size_t)((b[2]<<8)|b[3]); hdr=4;
    } else if(plen==127){
        if(avail < 10) return 0;
        plen=0; for(int i=2;i<10;i++) plen=(plen<<8)|b[i];
        hdr=10;
    }
    *hdr_out=hdr; *plen_out=(uint64_t)plen;
    return 1;
}

/* Envelope scraper, fragment buffer and frame header helper live beside
 * ws.c and are included here; ws_safety compiles this translation unit
 * whole on the host. */
#include "ws_env.c"
#include "ws_frag.c"
#include "ws_frame.c"

static void ws_capture_token(ws_t *w){
    if(!w) return;
    /* A matching field name elsewhere in a dispatch is not a credential
     * rotation. Wait for the envelope to identify READY before publishing
     * either server-issued value; discard them once another event is known. */
    if(!ws_env_is_ready(&w->env)){
        if(w->env.have_op && w->env.have_t){
            memset(w->env.auth_token, 0, sizeof w->env.auth_token);
            w->env.have_auth_token = 0;
            memset(w->env.qos_token, 0, sizeof w->env.qos_token);
            w->env.have_qos_token = 0;
        }
        return;
    }
    if(!w->rotated_token[0])
        ws_env_take_auth_token(&w->env, w->rotated_token, sizeof w->rotated_token);
    else {
        memset(w->env.auth_token, 0, sizeof w->env.auth_token);
        w->env.have_auth_token = 0;
    }
    if(!w->rotated_qos[0])
        ws_env_take_qos_token(&w->env, w->rotated_qos, sizeof w->rotated_qos);
    else {
        memset(w->env.qos_token, 0, sizeof w->env.qos_token);
        w->env.have_qos_token = 0;
    }
}

/* Called when the frame currently being drained has had all of its payload
 * consumed (skip_left == 0). A non-final fragment leaves the message in
 * streaming state and returns 0 so the caller keeps looping for the next
 * continuation frame; a final frame (or single oversized frame) reports the
 * message or the "skipped" result via *out_len and returns 1. */
static int ws_drain_complete(ws_t *w, char *buf, size_t cap,
                             int *opcode_out, int *fin_out, int *out_len){
    *out_len = 0;
    if(w->frag_stream && !w->skip_fin){
        /* Envelope may become complete mid-message; report it early (same
         * contract as a single oversized frame) and keep draining. */
        if(w->env_active && !w->env_reported && ws_env_complete(&w->env)){
            size_t n = ws_env_render(&w->env, buf, cap);
            if(n){
                w->env_reported = 1;
                if(opcode_out) *opcode_out = 1;
                if(fin_out) *fin_out = 0;
                *out_len = (int)n;
                return 1;
            }
        }
        return 0;
    }
    w->frag_stream = 0;
    if(opcode_out) *opcode_out = w->skip_op;
    if(fin_out) *fin_out = w->skip_fin;
    if(w->env_active){
        if(w->env_reported){
            /* Envelope already delivered; only the tail needed discarding. */
            w->env_active = 0; w->env_reported = 0;
            *out_len = 0;
            return 1;
        }
        log_msg("ws: drain end, envelope incomplete "
                "(op=%d %s s=%d %s t=%d %s win=%zu)",
                w->env.have_op, w->env.op,
                w->env.have_s, w->env.s,
                w->env.have_t, w->env.t, w->env.winlen);
        size_t n = ws_env_render(&w->env, buf, cap);
        w->env_active = 0; w->env_reported = 0;
        if(n){ *out_len = (int)n; return 1; }
    }
    *out_len = -3;
    return 1;
}

int ws_recv_frame(ws_t *w, char *buf, size_t cap, int *opcode_out, int *fin_out){
    if(!w || !w->connected || !buf || cap==0) return -1;
    for(;;){
        /* compact consumed bytes to the front */
        if(w->rpos>0){
            memmove(w->rbuf, w->rbuf+w->rpos, w->rlen-w->rpos);
            w->rlen -= w->rpos; w->rpos = 0;
        }
        if(w->skip_left>0){
            /* Draining an oversized frame. Every discarded byte is fed to the
             * envelope scraper first, so op/s/t survive without buffering. */
            size_t have = w->rlen - w->rpos;
            size_t take = have < (size_t)w->skip_left ? have : (size_t)w->skip_left;
            if(take && w->env_active){
                ws_env_feed(&w->env, w->rbuf + w->rpos, take);
                ws_capture_token(w);
            }
            w->skip_left -= take; w->rpos += take;
            if(w->rpos >= w->rlen){ w->rpos=0; w->rlen=0; }
            /* Hand back the envelope as soon as op/s/t are known instead of
             * after the whole body. A 5.8 MB READY took longer to stream than
             * the 20 s identify deadline, so waiting gave
             * "no READY after identify (timeout)" even though the frame was
             * arriving perfectly. The remainder keeps draining on later
             * calls: skip_left and env live in the ws_t, so the next
             * ws_recv_frame() resumes exactly where this one stopped. */
            if(w->env_active && !w->env_reported && ws_env_complete(&w->env)){
                size_t n = ws_env_render(&w->env, buf, cap);
                if(n){
                    w->env_reported = 1;
                    if(opcode_out)*opcode_out = w->skip_op;
                    if(fin_out)*fin_out = w->skip_fin;
                    log_msg("ws: envelope reported early, %lluB still draining",
                            (unsigned long long)w->skip_left);
                    return (int)n;
                }
            }
            if(w->skip_left==0){
                int rl = 0;
                if(!ws_drain_complete(w, buf, cap, opcode_out, fin_out, &rl))
                    continue; /* non-final fragment: wait for the next one */
                return rl;
            }
        } else {
            size_t hdr; uint64_t plen;
            if(peek_frame(w,&hdr,&plen)){
                const unsigned char *b = w->rbuf + w->rpos;
                int fin=(b[0]&0x80)!=0, wire_op=b[0]&0x0f;
                if(!ws_frame_header_valid(b, plen)){
                    log_msg("ws: protocol violation op=%d fin=%d plen=%llu b1=0x%02x b2=0x%02x",
                        b[0]&0x0f, (b[0]&0x80)!=0, (unsigned long long)plen, b[0], b[1]);
                    return -2;
                }
                /* Continuation frame of a fragmented message already being
                 * streamed through ws_env (total size exceeded WS_BODY_MAX).
                 * Drain it with the same skip_left machinery and keep feeding
                 * the envelope/token scanner. */
                if(w->frag_stream){
                    if(wire_op != 0){
                        log_msg("ws: expected continuation frame, got op=%d", wire_op);
                        return -2;
                    }
                    w->rpos += hdr;
                    w->skip_left = plen;
                    w->skip_fin = fin;
                    w->skip_op = 1;
                    size_t avail2 = w->rlen - w->rpos;
                    size_t take2 = avail2 < (size_t)w->skip_left
                                   ? avail2 : (size_t)w->skip_left;
                    if(take2){
                        if(w->env_active){
                            ws_env_feed(&w->env, w->rbuf + w->rpos, take2);
                            ws_capture_token(w);
                        }
                        w->skip_left -= take2; w->rpos += take2;
                    }
                    if(w->rpos >= w->rlen){ w->rpos=0; w->rlen=0; }
                    if(w->skip_left == 0){
                        int rl = 0;
                        if(!ws_drain_complete(w, buf, cap, opcode_out, fin_out, &rl))
                            continue;
                        return rl;
                    }
                    continue;
                }
                /* Fragmented data message (text start + continuations). Small
                 * messages are buffered whole and reassembled below; as soon
                 * as the total exceeds WS_BODY_MAX switch to streaming through
                 * ws_env, seeding it with the fragments buffered so far. Real
                 * READYs are multi-megabyte and may arrive fragmented. */
                if(wire_op == 0 || (wire_op == 1 && !fin)){
                    if(wire_op == 0 && !w->fragments.active){
                        log_msg("ws: continuation without start");
                        return -2;
                    }
                    if(wire_op == 1 && w->fragments.active){
                        log_msg("ws: new data frame inside fragmented message");
                        return -2;
                    }
                    uint64_t buffered = w->fragments.active
                        ? (uint64_t)w->fragments.len : 0;
                    if(plen > WS_BODY_MAX || buffered + plen > WS_BODY_MAX){
                        ws_env_init(&w->env);
                        w->env_active = 1;
                        w->env_reported = 0;
                        if(buffered){
                            ws_env_feed(&w->env, w->fragments.data,
                                        w->fragments.len);
                            ws_frag_reset(&w->fragments);
                            ws_capture_token(w);
                        }
                        log_msg("ws: streaming %s message (had %lluB, frame %lluB)",
                                fin ? "oversized final" : "fragmented",
                                (unsigned long long)buffered,
                                (unsigned long long)plen);
                        w->frag_stream = !fin;
                        w->skip_op = 1;
                        w->skip_fin = fin;
                        w->skip_left = plen;
                        w->rpos += hdr;
                        size_t avail2 = w->rlen - w->rpos;
                        size_t take2 = avail2 < (size_t)w->skip_left
                                       ? avail2 : (size_t)w->skip_left;
                        if(take2){
                            ws_env_feed(&w->env, w->rbuf + w->rpos, take2);
                            ws_capture_token(w);
                            w->skip_left -= take2; w->rpos += take2;
                        }
                        if(w->rpos >= w->rlen){ w->rpos=0; w->rlen=0; }
                        if(w->skip_left == 0){
                            int rl = 0;
                            if(!ws_drain_complete(w, buf, cap, opcode_out,
                                                  fin_out, &rl))
                                continue;
                            return rl;
                        }
                        continue;
                    }
                }
                /* Single oversized final data frame: never buffer. Stream
                 * through ws_env so a 12 MB READY costs a fixed 2 KB window;
                 * checking size before hdr+plen prevents uint64 overflow. */
                if(plen > WS_BODY_MAX){
                    log_msg("ws: oversized frame op=%d fin=%d plen=%llu (streamed, body cap %u)",
                        b[0]&0x0f, (b[0]&0x80)!=0, (unsigned long long)plen, WS_BODY_MAX);
                    size_t avail = w->rlen - w->rpos;
                    size_t h = (hdr < avail) ? hdr : avail;
                    w->rpos += h;
                    size_t payload_here = avail - h;
                    if((uint64_t)payload_here > plen) payload_here = (size_t)plen;
                    /* payload_here bytes are consumed and fed to the scanner
                     * right now: subtract them from skip_left AND advance
                     * rpos past them. Forgetting either double-feeds those
                     * bytes and ends the drain mid-frame. */
                    w->skip_left = plen - payload_here;
                    w->skip_op = wire_op;
                    w->skip_fin = fin;
                    w->frag_stream = 0;
                    if(wire_op == 1){
                        ws_env_init(&w->env);
                        w->env_active = 1;
                        w->env_reported = 0;
                        if(payload_here){
                            ws_env_feed(&w->env, w->rbuf + w->rpos, payload_here);
                            ws_capture_token(w);
                        }
                    } else {
                        w->env_active = 0;
                        w->env_reported = 0;
                    }
                    w->rpos += payload_here;
                    if(w->rpos >= w->rlen){ w->rpos=0; w->rlen=0; }
                    if(w->skip_left == 0){
                        int rl = 0;
                        if(!ws_drain_complete(w, buf, cap, opcode_out, fin_out, &rl))
                            continue;
                        return rl;
                    }
                    continue;
                }
                uint64_t total = (uint64_t)hdr + plen;
                if(total > (uint64_t)w->rcap){
                    size_t ncap=w->rcap;
                    while(ncap < (size_t)total && ncap < WS_RBUF_MAX) ncap*=2;
                    unsigned char *nb=(unsigned char*)realloc(w->rbuf,ncap);
                    if(nb){ w->rbuf=nb; w->rcap=ncap; log_msg("ws: rbuf grown to %zu", ncap); }
                    else {
                        /* Once per connection. This used to log on every
                         * loop pass and buried the actual cause under 20
                         * identical lines. */
                        if(!w->grow_warned){
                            w->grow_warned = 1;
                            log_msg("ws: rbuf grow fail (want %zu, have %zu); "
                                    "console likely out of memory", ncap, w->rcap);
                        }
                    }
                }
                if((uint64_t)(w->rlen-w->rpos) >= total){
                    if(wire_op == 0 || wire_op == 1){
                        const unsigned char *message = NULL;
                        size_t message_len = 0;
                        int fr = ws_frag_feed(&w->fragments, wire_op, fin,
                                              b + hdr, (size_t)plen,
                                              &message, &message_len);
                        w->rpos += (size_t)total;
                        if(w->rpos >= w->rlen){ w->rpos=0; w->rlen=0; }
                        if(fr < 0){
                            if(fr == -2){
                                log_msg("ws: oversized fragmented message skipped");
                                return -3;
                            }
                            log_msg("ws: invalid text fragment sequence");
                            return -2;
                        }
                        if(fr == 0) continue;
                        if(message_len == 0){
                            ws_frag_reset(&w->fragments);
                            return -3;
                        }
                        /* Feed the envelope/token scraper for EVERY message,
                         * not just ones bigger than the caller's buffer: a
                         * READY that fits in 2 KB can still carry a rotated
                         * auth_token. */
                        ws_env_init(&w->env);
                        ws_env_feed(&w->env, message, message_len);
                        ws_capture_token(w);
                        if(message_len >= cap){
                            size_t n = ws_env_render(&w->env, buf, cap);
                            ws_frag_reset(&w->fragments);
                            if(opcode_out)*opcode_out=1;
                            if(fin_out)*fin_out=1;
                            if(n) return (int)n;
                            return -3; /* never expose a truncated JSON envelope */
                        }
                        memcpy(buf, message, message_len);
                        buf[message_len] = 0;
                        ws_frag_reset(&w->fragments);
                        if(opcode_out)*opcode_out=1;
                        if(fin_out)*fin_out=1;
                        return (int)message_len;
                    }
                    size_t copy = (size_t)plen;
                    if(copy > cap-1) copy = cap-1;
                    memcpy(buf, b+hdr, copy);
                    buf[copy]=0;
                    w->rpos += (size_t)total;
                    if(w->rpos >= w->rlen){ w->rpos=0; w->rlen=0; }
                    if(opcode_out)*opcode_out=wire_op;
                    if(fin_out)*fin_out=fin;
                    return (int)copy;
                }
            }
            if(w->rlen == w->rcap){
                /* skip_left is 0 in this branch (the drain runs above), and
                 * the buffer is full with no complete parseable frame. */
                log_msg("ws: buffer full with no frame; dropping %zuB and reconnecting", w->rlen);
                w->rpos=0; w->rlen=0; return -2;
            }
        }
        int rd = tls_read((tls_ctx_t*)w->tls, (char*)w->rbuf+w->rlen, w->rcap-w->rlen);
        if(rd > 0){ w->rlen += (size_t)rd; continue; }
        if(rd == 0) return 0; /* no data yet */
        return -1; /* closed / error */
    }
}

int ws_close(ws_t *w){
    if(!w) return -1;
    if(!w->connected){
        /* A fault during ws_connect() can leave tls/fd assigned while
         * connected is still 0; close them so supervisor retries don't leak. */
        if(w->tls){
            tls_free((tls_ctx_t*)w->tls); w->tls=NULL; /* closes w->fd */
        } else if(w->fd >= 0){
#ifdef ORBISRPC_SDK_PAYLOAD
            close(w->fd);
#else
            sceNetSocketClose(w->fd);
#endif
        }
        w->fd=-1; w->sock=-1;
        if(w->rbuf) memset(w->rbuf, 0, w->rcap);
        free(w->rbuf); w->rbuf=NULL; w->rcap=0; w->rlen=0; w->rpos=0;
            memset(&w->env, 0, sizeof w->env);
        ws_frag_reset(&w->fragments);
        w->frag_stream = 0; w->env_active = 0; w->env_reported = 0;
        return 0;
    }
    {
        static const unsigned char close_ok[2] = { 0x03, 0xE8 }; /* 1000 */
        ws_send_control(w, 0x8, close_ok, sizeof close_ok); /* best-effort masked CLOSE */
    }
    tls_free((tls_ctx_t*)w->tls);     /* closes w->fd */
    if(w->rbuf) memset(w->rbuf, 0, w->rcap);
    free(w->rbuf); w->rbuf=NULL; w->rcap=0;
    /* rotated_token is deliberately NOT cleared here: the daemon persists it
     * after the tick that returned the close, and clearing it on ws_close
     * lost a captured rotation. discord_clear_credentials() wipes it. */
    memset(&w->env, 0, sizeof w->env);
    ws_frag_reset(&w->fragments);
    w->connected=0; w->sock=-1; w->tls=NULL; w->fd=-1; w->rlen=0; w->rpos=0;
    w->skip_left=0; w->frag_stream=0; w->env_active=0; w->env_reported=0;
    return 0;
}
