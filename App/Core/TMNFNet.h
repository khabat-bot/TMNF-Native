#ifndef TMNFNET_H
#define TMNFNET_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Online networking for the native game: DNS, the local IPv4 address and an
 * HTTP/HTTPS client with legacy TLS 1.0 for the Nadeo master servers. The
 * WinINet and Winsock handlers in TMNFWin32.c use this layer; all blocking
 * work runs on worker threads, never on the game's emulation thread. */

#define TMNF_NET_MAX_HEADERS 64

typedef struct TmnfNetHeader {
    char *name;   /* lower-case header name */
    char *value;
} TmnfNetHeader;

typedef struct TmnfHttpResult {
    int ok;
    int status;
    char status_text[64];
    char final_url[2048];
    TmnfNetHeader headers[TMNF_NET_MAX_HEADERS];
    int header_count;
    uint8_t *body;
    size_t body_len;
    int error;            /* WinINet error code (12000..) when ok == 0 */
    char error_msg[160];
} TmnfHttpResult;

typedef struct TmnfHttpJob TmnfHttpJob;

/* Starts one HTTP/HTTPS request on a worker thread. Copies method, url,
 * headers (a raw "Name: value\r\n..." block or NULL) and body. */
TmnfHttpJob *tmnf_net_http_start(const char *method, const char *url,
                                 const char *headers, const uint8_t *body, size_t body_len,
                                 int no_auto_redirect);
int tmnf_net_http_job_done(TmnfHttpJob *job);
int tmnf_net_http_job_wait(TmnfHttpJob *job, int timeout_ms);
/* Moves the finished result into out (caller frees it with
 * tmnf_net_http_result_free). Returns 1 when the job was done. */
int tmnf_net_http_job_take(TmnfHttpJob *job, TmnfHttpResult *out);
void tmnf_net_http_job_release(TmnfHttpJob *job);
void tmnf_net_http_result_free(TmnfHttpResult *res);
const char *tmnf_net_http_result_header(const TmnfHttpResult *res, const char *name);

/* Resolves host to an IPv4 address in host byte order (a<<24|b<<16|c<<8|d).
 * Returns 0 when the name does not resolve. */
uint32_t tmnf_net_resolve_ipv4(const char *host);
/* The phone's current IPv4 address (host byte order), 127.0.0.1 as fallback. */
uint32_t tmnf_net_local_ipv4(void);
/* Fills the local host name ("tmnf") and dotted IPv4 address. */
void tmnf_net_local_info(char *host, size_t host_cap, char *ip, size_t ip_cap);
void tmnf_net_global_init(void);
/* Parses the HTTP URL forms the request path builder relies on and returns 1
 * on pass (query-only URLs, ports, fragments and query-only redirects). */
int tmnf_net_url_parse_self_test(char *log, size_t log_cap);

#ifdef __cplusplus
}
#endif

#endif
