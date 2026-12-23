/* netresolve.h - DNS resolution and TCP/TLS connection with fallbacks.
 *
 * The PS4 network stack and some home routers intermittently fail A lookups,
 * answer with a private/captive-portal address, or route the first reachable
 * edge IP to something that drops TLS. Callers that need a hostname go
 * through this module:
 *   - system resolver, dropping non-public answers for hostnames
 *   - bounded parallel UDP DNS to public resolvers (Cloudflare / Google /
 *     Quad9 / OpenDNS)
 *   - DNS-over-TCP to public resolvers when UDP/53 is filtered
 *   - DNS-over-HTTPS (dns.google / dns.quad9.net) when port 53 is blocked
 *   - known anycast IP fallbacks for Discord and raw GitHub hosts
 * and try every candidate IP through both TCP connect and the TLS handshake.
 * Results are cached with a TTL; if every cached candidate fails the cache is
 * invalidated and a fresh resolution is attempted before giving up.
 */
#ifndef ORBISRPC_NETRESOLVE_H
#define ORBISRPC_NETRESOLVE_H

#include <netinet/in.h>
#include "tls.h"

#define NETRESOLVE_MAX_CANDIDATES 24

int netresolve_is_public(const struct in_addr *a);

/* Resolve host to up to max IPv4 candidates in out. IPv4 literals are
 * returned verbatim. Returns the number of addresses written (0 on failure). */
int netresolve_ipv4(const char *host, struct in_addr *out, int max);

/* Drop the cached answer for host and make the next resolution rotate its
 * candidate order, so a connection that failed above the TLS layer does not
 * pin the next attempt to the same edge IP. */
void netresolve_invalidate(const char *host);

/* Resolve host and return a connected TCP socket, trying each candidate in
 * turn with connect_timeout_s per candidate. On total failure the cache is
 * invalidated and one fresh resolution is tried. Returns fd >= 0 or -1. */
int netresolve_connect(const char *host, int port, int connect_timeout_s);

/* Resolve host, connect a TCP socket, and complete the TLS handshake with
 * host as SNI/certificate name. Tries the next candidate IP if either TCP
 * or TLS fails, then refreshes DNS and tries any newly discovered addresses.
 * nonblock != 0 leaves the socket non-blocking for callers that pump
 * tls_read() themselves; 0 keeps blocking reads with io_timeout_s.
 * On success returns 0, sets *out_tls (caller frees with tls_free, which also
 * closes the fd) and *out_fd. On failure returns -1 and closes everything. */
#ifdef ORBISRPC_NETRESOLVE_TEST
/* Unit-test seams for pure parsers/normalizers (host stress tests only). */
int netresolve_test_dns_parse(const unsigned char *buf, size_t len, uint16_t id,
                              struct in_addr *out, int *count, int max);
int netresolve_test_doh_parse(const unsigned char *raw, size_t rawlen,
                              uint16_t id, struct in_addr *out, int *count,
                              int max);
int netresolve_test_normalize(const char *in, char *out, size_t cap);
int netresolve_test_build_query(const char *host, uint16_t id,
                                unsigned char *q, size_t cap, size_t *out_len);
#endif

#ifdef ORBISRPC_SDK_PAYLOAD
int netresolve_tls_connect(const char *host, int port, int connect_timeout_s,
                           int io_timeout_s, int nonblock,
                           tls_ctx_t **out_tls, int *out_fd);
#endif

#endif
