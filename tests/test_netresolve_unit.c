/* test_netresolve_unit.c - adversarial parser/cache-input stress for netresolve.
 *
 * Compiled against ../orbisrpc/netresolve.c with -DORBISRPC_NETRESOLVE_TEST so
 * the pure DNS/DoH parsers are reachable without any network or TLS state.
 * Runs under ASAN/UBSAN in `make -C tests asan`. */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>
#include "netresolve.h"

/* netresolve.c's only external dependency on the host build. */
void log_msg(const char *fmt, ...){
    (void)fmt;
}

static size_t put16(unsigned char *p, uint16_t v){
    p[0] = (unsigned char)(v >> 8); p[1] = (unsigned char)(v & 0xff);
    return 2;
}

/* Build a DNS response for query id with an answer section from raw RR bytes. */
static size_t mk_dns(unsigned char *b, size_t cap, uint16_t id, uint16_t flags,
                     uint16_t an, const unsigned char *rr, size_t rrlen){
    memset(b, 0, cap);
    assert(cap >= 12 + rrlen);
    put16(b, id);
    put16(b + 2, (uint16_t)(0x8000 | flags));
    put16(b + 4, 0); /* qdcount 0 */
    put16(b + 6, an);
    memcpy(b + 12, rr, rrlen);
    return 12 + rrlen;
}

static size_t mk_a_rr(unsigned char *p, const unsigned char ip[4]){
    /* name = pointer to offset 0 (safe skip; parser never follows it) */
    p[0] = 0xc0; p[1] = 0x00;
    put16(p + 2, 1);   /* type A */
    put16(p + 4, 1);   /* class IN */
    put16(p + 6, 0);   /* ttl hi */
    put16(p + 8, 60);  /* ttl lo */
    put16(p + 10, 4);  /* rdlength */
    memcpy(p + 12, ip, 4);
    return 16;
}

static void test_dns_parser(void){
    struct in_addr out[8];
    int n;
    unsigned char buf[600];
    unsigned char rr[256];
    size_t rrlen, len;

    /* valid response with two public A records */
    const unsigned char a1[4] = { 162, 159, 133, 234 };
    const unsigned char a2[4] = { 162, 159, 134, 234 };
    rrlen = mk_a_rr(rr, a1);
    rrlen += mk_a_rr(rr + rrlen, a2);
    len = mk_dns(buf, sizeof buf, 0x1234, 0, 2, rr, rrlen);
    n = 0;
    assert(netresolve_test_dns_parse(buf, len, 0x1234, out, &n, 8) == 2);
    assert(n == 2 && out[0].s_addr == inet_addr("162.159.133.234"));
    assert(out[1].s_addr == inet_addr("162.159.134.234"));

    /* wrong transaction id, query instead of response, error rcode, TC bit */
    n = 0; assert(netresolve_test_dns_parse(buf, len, 0x1235, out, &n, 8) < 0);
    n = 0; assert(netresolve_test_dns_parse(buf, len, 0x1234, out, &n, 8) == 2);
    {
        unsigned char b2[64];
        size_t l2 = mk_dns(b2, sizeof b2, 7, 0x0003 /* NXDOMAIN */, 1, rr, 16);
        n = 0; assert(netresolve_test_dns_parse(b2, l2, 7, out, &n, 8) < 0);
        l2 = mk_dns(b2, sizeof b2, 7, 0x0200 /* TC */, 1, rr, 16);
        n = 0; assert(netresolve_test_dns_parse(b2, l2, 7, out, &n, 8) == -2);
        /* QR bit clear */
        b2[2] &= 0x7f;
        n = 0; assert(netresolve_test_dns_parse(b2, l2, 7, out, &n, 8) < 0);
    }

    /* truncated at every byte offset must be rejected, never read past end */
    for(size_t cut = 0; cut < len; cut++){
        n = 0;
        int r = netresolve_test_dns_parse(buf, cut, 0x1234, out, &n, 8);
        assert(r <= 2);
    }

    /* private / reserved answers are dropped */
    const unsigned char priv[4] = { 192, 168, 1, 5 };
    rrlen = mk_a_rr(rr, priv);
    len = mk_dns(buf, sizeof buf, 9, 0, 1, rr, rrlen);
    n = 0; assert(netresolve_test_dns_parse(buf, len, 9, out, &n, 8) == 0 && n == 0);

    /* duplicate answers and capacity limit */
    rrlen = mk_a_rr(rr, a1);
    rrlen += mk_a_rr(rr + rrlen, a1);
    len = mk_dns(buf, sizeof buf, 9, 0, 2, rr, rrlen);
    n = 0; assert(netresolve_test_dns_parse(buf, len, 9, out, &n, 8) == 1 && n == 1);
    n = 0; assert(netresolve_test_dns_parse(buf, len, 9, out, &n, 0) == 0 && n == 0);

    /* ANCOUNT larger than records present -> malformed */
    n = 0; assert(netresolve_test_dns_parse(buf, len, 9, out, &n, 8) == 1);
    put16(buf + 6, 5);
    n = 0; assert(netresolve_test_dns_parse(buf, len, 9, out, &n, 8) < 0);

    /* rdlength overflow */
    len = mk_dns(buf, sizeof buf, 9, 0, 1, rr, 16);
    put16(buf + 12 + 10, 250);
    n = 0; assert(netresolve_test_dns_parse(buf, len, 9, out, &n, 8) < 0);

    /* compression pointer at end of packet, invalid label types */
    {
        unsigned char bad[32];
        memset(bad, 0, sizeof bad);
        put16(bad, 1); put16(bad + 2, 0x8000); put16(bad + 6, 1);
        bad[12] = 0xc0; /* pointer with no second byte */
        n = 0; assert(netresolve_test_dns_parse(bad, 13, 1, out, &n, 8) < 0);
        bad[12] = 0x40; /* reserved label type */
        n = 0; assert(netresolve_test_dns_parse(bad, 13, 1, out, &n, 8) < 0);
        bad[12] = 63;   /* label runs past packet */
        n = 0; assert(netresolve_test_dns_parse(bad, 20, 1, out, &n, 8) < 0);
    }
}

static void test_doh_parser(void){
    struct in_addr out[8];
    int n;
    unsigned char dns[64];
    unsigned char rr[16];
    const unsigned char a1[4] = { 162, 159, 130, 234 };
    size_t rrlen = mk_a_rr(rr, a1);
    size_t dlen = mk_dns(dns, sizeof dns, 0x4242, 0, 1, rr, rrlen);
    unsigned char body[512];
    int bl = snprintf((char *)body, sizeof body,
        "HTTP/1.1 200 OK\r\nContent-Type: application/dns-message\r\n"
        "Content-Length: %zu\r\n\r\n", dlen);
    memcpy(body + bl, dns, dlen);
    n = 0;
    assert(netresolve_test_doh_parse(body, (size_t)bl + dlen, 0x4242, out, &n, 8) == 1);
    assert(n == 1 && out[0].s_addr == inet_addr("162.159.130.234"));

    /* short body for the declared Content-Length is rejected */
    n = 0;
    assert(netresolve_test_doh_parse(body, (size_t)bl + dlen - 1, 0x4242, out, &n, 8) < 0);
    /* extra trailing bytes are trimmed by Content-Length */
    memcpy(body + bl + dlen, "JUNKJUNK", 8);
    n = 0;
    assert(netresolve_test_doh_parse(body, (size_t)bl + dlen + 8, 0x4242, out, &n, 8) == 1);

    /* non-2xx, missing terminator, wrong scheme */
    n = 0;
    memcpy(body, "HTTP/1.1 500 X\r\n", 16);
    assert(netresolve_test_doh_parse(body, (size_t)bl + dlen, 0x4242, out, &n, 8) < 0);
    n = 0;
    memcpy(body, "HTTP/1.1 200 OK\r\n", 17);
    assert(netresolve_test_doh_parse(body, 17, 0x4242, out, &n, 8) < 0);
    n = 0;
    memcpy(body, "HTTP/1.1 200 OK\r\n", 17);
    { int x = snprintf((char *)body + 17, sizeof body - 17, "\r\n");
      memcpy(body + 17 + x, dns, dlen);
      assert(netresolve_test_doh_parse(body, (size_t)17 + (size_t)x + dlen,
                                       0x4242, out, &n, 8) == 1); }

    /* chunked transfer encoding: valid, truncated, bad CRLF, bad size */
    {
        unsigned char raw[512];
        char chunk[32];
        static const char *hdr = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
        size_t p = (size_t)snprintf((char *)raw, sizeof raw, "%s", hdr);
        int cl = snprintf(chunk, sizeof chunk, "%zx\r\n", dlen);
        memcpy(raw + p, chunk, (size_t)cl); p += (size_t)cl;
        memcpy(raw + p, dns, dlen); p += dlen;
        memcpy(raw + p, "\r\n0\r\n\r\n", 7); p += 7;
        n = 0;
        assert(netresolve_test_doh_parse(raw, p, 0x4242, out, &n, 8) == 1);
        for(size_t cut = 0; cut < p; cut++){
            n = 0;
            int r = netresolve_test_doh_parse(raw, cut, 0x4242, out, &n, 8);
            assert(r <= 1);
        }
        /* remove terminating zero chunk -> incomplete framing */
        n = 0;
        assert(netresolve_test_doh_parse(raw, p - 5, 0x4242, out, &n, 8) < 0);
        /* corrupt the CRLF after the chunk payload */
        raw[p - 7] = 'X';
        n = 0;
        assert(netresolve_test_doh_parse(raw, p, 0x4242, out, &n, 8) < 0);
    }

    /* short/garbage bodies */
    for(size_t cut = 0; cut < (size_t)bl + dlen; cut++){
        n = 0;
        int r = netresolve_test_doh_parse(body, cut, 0x4242, out, &n, 8);
        assert(r <= 1);
    }
}

static void test_host_rules(void){
    char out[256];
    unsigned char q[512];
    size_t qn = 0;
    assert(netresolve_test_normalize("Discord.COM.", out, sizeof out) == 0);
    assert(!strcmp(out, "discord.com"));
    assert(netresolve_test_normalize("", out, sizeof out) != 0);
    assert(netresolve_test_normalize(".", out, sizeof out) != 0);
    assert(netresolve_test_normalize("a..b", out, sizeof out) != 0);
    assert(netresolve_test_normalize("-ok.example", out, sizeof out) == 0);
    assert(netresolve_test_normalize("bad host", out, sizeof out) != 0);
    assert(netresolve_test_normalize("evil.com/", out, sizeof out) != 0);
    assert(netresolve_test_normalize("a\"b.com", out, sizeof out) != 0);
    char big[80]; memset(big, 'a', 64); big[64] = 0;
    assert(netresolve_test_normalize(big, out, sizeof out) != 0);
    memset(big, 'a', 63); big[63] = 0;
    assert(netresolve_test_normalize(big, out, sizeof out) == 0);
    assert(netresolve_test_normalize("gateway.discord.gg", out, 8) != 0);

    assert(netresolve_test_build_query("gateway.discord.gg", 0x1234, q, sizeof q, &qn) == 0);
    assert(qn == 12 + 1 + 7 + 1 + 7 + 1 + 2 + 1 + 4);
    assert(q[0] == 0x12 && q[1] == 0x34);
    assert(q[12] == 7 && !memcmp(q + 13, "gateway", 7));

    /* public address classifier */
    struct in_addr a;
    assert(inet_pton(AF_INET, "162.159.133.234", &a) == 1 && netresolve_is_public(&a));
    static const char *const blocked[] = {
        "0.0.0.0", "10.1.2.3", "100.64.0.1", "127.0.0.1", "169.254.1.1",
        "172.16.0.1", "192.168.1.1", "192.0.2.1", "198.18.0.1",
        "198.51.100.1", "203.0.113.1", "224.0.0.1", "255.255.255.255", NULL
    };
    for(int i = 0; blocked[i]; i++){
        assert(inet_pton(AF_INET, blocked[i], &a) == 1);
        assert(!netresolve_is_public(&a));
    }
}

static uint32_t rng_state = 0x12345678u;
static uint32_t xr(void){
    uint32_t x = rng_state;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return rng_state = x;
}

static void test_fuzz_parsers(void){
    unsigned char buf[1200];
    unsigned char outbuf[1024];
    struct in_addr out[8];
    /* Pure random noise, plus random DNS headers wrapped in random HTTP. */
    for(int it = 0; it < 40000; it++){
        size_t len = xr() % sizeof buf;
        for(size_t i = 0; i < len; i++) buf[i] = (unsigned char)xr();
        uint16_t id = (uint16_t)xr();
        if((it & 1) && len >= 2){ buf[0] = (unsigned char)(id >> 8); buf[1] = (unsigned char)(id & 0xff); }
        int n = 0;
        int r = netresolve_test_dns_parse(buf, len, id, out, &n, 8);
        assert(r <= 8 && n >= 0 && n <= 8);
        int n2 = 0;
        r = netresolve_test_doh_parse(buf, len, id, out, &n2, 8);
        assert(r <= 8 && n2 >= 0 && n2 <= 8);

        /* random bytes after a valid HTTP header, including chunked framing */
        size_t hlen = (size_t)snprintf((char *)outbuf, sizeof outbuf,
            "HTTP/1.1 200 OK\r\n%sContent-Length: %u\r\n\r\n",
            (it & 2) ? "Transfer-Encoding: chunked\r\n" : "",
            (unsigned)(xr() % 600));
        size_t blen = xr() % (sizeof outbuf - hlen);
        for(size_t i = 0; i < blen; i++) outbuf[hlen + i] = (unsigned char)xr();
        n2 = 0;
        r = netresolve_test_doh_parse(outbuf, hlen + blen, id, out, &n2, 8);
        assert(r <= 8 && n2 >= 0 && n2 <= 8);
    }
}

int main(void){
    test_dns_parser();
    test_doh_parser();
    test_host_rules();
    test_fuzz_parsers();
    puts("netresolve unit tests passed");
    return 0;
}
