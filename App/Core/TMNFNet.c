#include "TMNFNet.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"

#define NET_CONNECT_TIMEOUT_MS 10000
#define NET_IO_TIMEOUT_SEC 15
#define NET_MAX_ATTEMPTS 6
#define NET_MAX_RESPONSE_BYTES (48u * 1024u * 1024u)
#define NET_MAX_HEADER_KV 64
#define NET_MAX_URL 2048

static pthread_once_t g_net_once = PTHREAD_ONCE_INIT;
static void net_global_init_once(void) {
    signal(SIGPIPE, SIG_IGN);
}
void tmnf_net_global_init(void) {
    pthread_once(&g_net_once, net_global_init_once);
}

/* ---- Local address and host name ---------------------------------------- */

uint32_t tmnf_net_local_ipv4(void) {
    struct ifaddrs *ifa = NULL;
    uint32_t best = 0u;
    if (getifaddrs(&ifa) == 0) {
        for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
            if (!(p->ifa_flags & IFF_UP)) continue;
            struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
            uint32_t ip = ntohl(sin->sin_addr.s_addr);
            if (ip == 0u) continue;
            if ((ip >> 24) == 127u) continue;
            if (p->ifa_name && strncmp(p->ifa_name, "en", 2) == 0) { best = ip; break; }
            if (!best) best = ip;
        }
        freeifaddrs(ifa);
    }
    if (!best) best = 0x7F000001u;
    return best;
}

static void u32_to_ipv4(uint32_t ip, char *out, size_t cap) {
    snprintf(out, cap, "%u.%u.%u.%u",
             (unsigned)((ip >> 24) & 0xFFu), (unsigned)((ip >> 16) & 0xFFu),
             (unsigned)((ip >> 8) & 0xFFu), (unsigned)(ip & 0xFFu));
}

void tmnf_net_local_info(char *host, size_t host_cap, char *ip, size_t ip_cap) {
    if (host && host_cap > 0u) snprintf(host, host_cap, "tmnf");
    if (ip && ip_cap > 0u) u32_to_ipv4(tmnf_net_local_ipv4(), ip, ip_cap);
}

/* ---- DNS ----------------------------------------------------------------- */

#define DNS_CACHE_MAX 32
typedef struct {
    char host[256];
    uint32_t ip;
} NetDnsCacheEntry;
static pthread_mutex_t g_dns_mu = PTHREAD_MUTEX_INITIALIZER;
static NetDnsCacheEntry g_dns_cache[DNS_CACHE_MAX];
static int g_dns_cache_count = 0;
static int g_dns_cache_next = 0;

static uint32_t dns_parse_ipv4(const char *host) {
    struct in_addr a;
    if (inet_pton(AF_INET, host, &a) != 1) return 0u;
    return ntohl(a.s_addr);
}

uint32_t tmnf_net_resolve_ipv4(const char *host) {
    if (!host) return 0u;
    char name[256];
    size_t len = 0u;
    while (*host == ' ' || *host == '\t') host++;
    while (host[len] && len + 1u < sizeof(name)) {
        char c = host[len];
        if (c == '\r' || c == '\n') break;
        name[len++] = c;
    }
    while (len > 0u && (name[len - 1u] == ' ' || name[len - 1u] == '\t')) len--;
    name[len] = '\0';
    if (len == 0u) return 0u;

    uint32_t direct = dns_parse_ipv4(name);
    if (direct != 0u) return direct;
    if (strcasecmp(name, "localhost") == 0) return 0x7F000001u;
    if (strcasecmp(name, "tmnf") == 0 || strcasecmp(name, "tmnf-wasm") == 0 ||
        strcasecmp(name, "wasm-pc") == 0) {
        return tmnf_net_local_ipv4();
    }

    pthread_mutex_lock(&g_dns_mu);
    for (int i = 0; i < g_dns_cache_count; i++) {
        if (strcasecmp(g_dns_cache[i].host, name) == 0) {
            uint32_t ip = g_dns_cache[i].ip;
            pthread_mutex_unlock(&g_dns_mu);
            return ip;
        }
    }
    pthread_mutex_unlock(&g_dns_mu);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    uint32_t ip = 0u;
    if (getaddrinfo(name, NULL, &hints, &res) == 0 && res) {
        for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
            if (ai->ai_family != AF_INET || !ai->ai_addr) continue;
            struct sockaddr_in *sin = (struct sockaddr_in *)ai->ai_addr;
            ip = ntohl(sin->sin_addr.s_addr);
            if (ip != 0u) break;
        }
        freeaddrinfo(res);
    }
    if (ip == 0u) return 0u;

    pthread_mutex_lock(&g_dns_mu);
    int slot = -1;
    for (int i = 0; i < g_dns_cache_count; i++) {
        if (strcasecmp(g_dns_cache[i].host, name) == 0) { slot = i; break; }
    }
    if (slot < 0) {
        if (g_dns_cache_count < DNS_CACHE_MAX) {
            slot = g_dns_cache_count++;
        } else {
            slot = g_dns_cache_next;
            g_dns_cache_next = (g_dns_cache_next + 1) % DNS_CACHE_MAX;
        }
    }
    snprintf(g_dns_cache[slot].host, sizeof(g_dns_cache[slot].host), "%s", name);
    g_dns_cache[slot].ip = ip;
    pthread_mutex_unlock(&g_dns_mu);
    return ip;
}

/* ---- Small helpers ------------------------------------------------------- */

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} NetBuf;

static void buf_init(NetBuf *b) {
    b->data = NULL;
    b->len = 0u;
    b->cap = 0u;
}
static void buf_free(NetBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0u;
    b->cap = 0u;
}
static int buf_reserve(NetBuf *b, size_t extra, size_t max_len) {
    if (extra > max_len || b->len > max_len - extra) return 0;
    size_t need = b->len + extra + 1u;
    if (need <= b->cap) return 1;
    size_t ncap = b->cap ? b->cap * 2u : 4096u;
    while (ncap < need) ncap *= 2u;
    if (ncap > max_len + 1u) ncap = max_len + 1u;
    uint8_t *p = (uint8_t *)realloc(b->data, ncap);
    if (!p) return 0;
    b->data = p;
    b->cap = ncap;
    return 1;
}
static int buf_append(NetBuf *b, const void *src, size_t n, size_t max_len) {
    if (!buf_reserve(b, n, max_len)) return 0;
    if (n > 0u) memcpy(b->data + b->len, src, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 1;
}
static int buf_append_str(NetBuf *b, const char *s, size_t max_len) {
    return buf_append(b, s, strlen(s), max_len);
}
static int buf_appendf(NetBuf *b, size_t max_len, const char *fmt, ...) {
    char tmp[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return 0;
    if ((size_t)n >= sizeof(tmp)) n = (int)sizeof(tmp) - 1;
    return buf_append(b, tmp, (size_t)n, max_len);
}

static uint64_t net_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* ---- Header list --------------------------------------------------------- */

typedef struct {
    char name[64];
    char value[1024];
} NetHeaderKV;

static void trim_span(const char **start, const char **end) {
    while (*start < *end && (**start == ' ' || **start == '\t')) (*start)++;
    while (*end > *start && ((*end)[-1] == ' ' || (*end)[-1] == '\t' ||
                             (*end)[-1] == '\r' || (*end)[-1] == '\n')) (*end)--;
}

static int parse_header_block(const char *raw, NetHeaderKV *kv, int max_kv) {
    int count = 0;
    if (!raw) return 0;
    const char *p = raw;
    while (*p) {
        const char *line = p;
        while (*p && *p != '\n') p++;
        const char *end = p;
        if (*p == '\n') p++;
        const char *s = line, *e = end;
        int continued = (line < end && (*line == ' ' || *line == '\t'));
        trim_span(&s, &e);
        if (s >= e) continue;
        if (continued && count > 0) {
            const char *cs = s, *ce = e;
            trim_span(&cs, &ce);
            size_t cur = strlen(kv[count - 1].value);
            if (cur + 1u < sizeof(kv[count - 1].value) && ce > cs) {
                kv[count - 1].value[cur++] = ' ';
                size_t n = (size_t)(ce - cs);
                size_t room = sizeof(kv[count - 1].value) - 1u - cur;
                if (n > room) n = room;
                memcpy(kv[count - 1].value + cur, cs, n);
                kv[count - 1].value[cur + n] = '\0';
            }
            continue;
        }
        const char *colon = s;
        while (colon < e && *colon != ':') colon++;
        if (colon >= e || count >= max_kv) continue;
        const char *ns = s, *ne = colon;
        trim_span(&ns, &ne);
        const char *vs = colon + 1, *ve = e;
        trim_span(&vs, &ve);
        size_t nl = (size_t)(ne - ns);
        if (nl >= sizeof(kv[count].name)) nl = sizeof(kv[count].name) - 1u;
        size_t vl = (size_t)(ve - vs);
        if (vl >= sizeof(kv[count].value)) vl = sizeof(kv[count].value) - 1u;
        for (size_t i = 0u; i < nl; i++) kv[count].name[i] = (char)tolower((unsigned char)ns[i]);
        kv[count].name[nl] = '\0';
        memcpy(kv[count].value, vs, vl);
        kv[count].value[vl] = '\0';
        if (kv[count].name[0]) count++;
    }
    return count;
}

static const char *kv_find(const NetHeaderKV *kv, int count, const char *name) {
    for (int i = 0; i < count; i++) {
        if (strcasecmp(kv[i].name, name) == 0) return kv[i].value;
    }
    return NULL;
}

/* ---- URL parsing --------------------------------------------------------- */

typedef struct {
    int is_https;
    char host[256];
    int port;
    char path[NET_MAX_URL];
} NetUrl;

static int parse_url(const char *url, NetUrl *u) {
    memset(u, 0, sizeof(*u));
    if (!url) return 0;
    while (*url == ' ' || *url == '\t') url++;
    const char *p = url;
    if (strncasecmp(p, "https://", 8u) == 0) {
        u->is_https = 1;
        u->port = 443;
        p += 8;
    } else if (strncasecmp(p, "http://", 7u) == 0) {
        u->is_https = 0;
        u->port = 80;
        p += 7;
    } else {
        return 0;
    }
    const char *auth_end = p;
    while (*auth_end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') auth_end++;
    const char *at = p;
    while (at < auth_end && *at != '@') at++;
    if (at < auth_end) p = at + 1;
    const char *host_end = auth_end;
    const char *colon = NULL;
    for (const char *q = p; q < host_end; q++) {
        if (*q == ':') { colon = q; break; }
    }
    size_t hlen = (size_t)((colon ? colon : host_end) - p);
    if (hlen == 0u || hlen >= sizeof(u->host)) return 0;
    memcpy(u->host, p, hlen);
    u->host[hlen] = '\0';
    if (colon) {
        int port = 0;
        for (const char *q = colon + 1; q < host_end; q++) {
            if (*q < '0' || *q > '9') return 0;
            port = port * 10 + (*q - '0');
            if (port > 65535) return 0;
        }
        if (port <= 0) return 0;
        u->port = port;
    }
    const char *path = auth_end;
    if (*path == '\0' || *path == '#') {
        snprintf(u->path, sizeof(u->path), "/");
    } else {
        snprintf(u->path, sizeof(u->path), "%s", path);
        char *hash = strchr(u->path, '#');
        if (hash) *hash = '\0';
    }
    if (u->path[0] != '/') {
        size_t plen = strlen(u->path);
        if (plen + 2u >= sizeof(u->path)) return 0;
        memmove(u->path + 1, u->path, plen + 1u);
        u->path[0] = '/';
    }
    return 1;
}

static void resolve_redirect_url(const NetUrl *base, const char *loc, char *out, size_t cap) {
    char clean[NET_MAX_URL];
    size_t n = 0u;
    if (!loc) loc = "";
    while (*loc == ' ' || *loc == '\t') loc++;
    while (*loc && *loc != '\r' && *loc != '\n' && n + 1u < sizeof(clean)) clean[n++] = *loc++;
    while (n > 0u && (clean[n - 1u] == ' ' || clean[n - 1u] == '\t')) n--;
    clean[n] = '\0';
    if (strncasecmp(clean, "http://", 7u) == 0 || strncasecmp(clean, "https://", 8u) == 0) {
        snprintf(out, cap, "%s", clean);
        return;
    }
    const char *scheme = base->is_https ? "https" : "http";
    char port_part[16];
    port_part[0] = '\0';
    if ((base->is_https && base->port != 443) || (!base->is_https && base->port != 80)) {
        snprintf(port_part, sizeof(port_part), ":%d", base->port);
    }
    if (clean[0] == '/' && clean[1] == '/') {
        snprintf(out, cap, "%s:%s", scheme, clean);
    } else if (clean[0] == '/') {
        snprintf(out, cap, "%s://%s%s%s", scheme, base->host, port_part, clean);
    } else if (clean[0] == '?') {
        size_t plen = strcspn(base->path, "?#");
        snprintf(out, cap, "%s://%s%s%.*s%s", scheme, base->host, port_part,
                 (int)plen, base->path, clean);
    } else {
        const char *slash = strrchr(base->path, '/');
        size_t dir = slash ? (size_t)(slash - base->path + 1) : 1u;
        if (dir > sizeof(base->path)) dir = 1u;
        snprintf(out, cap, "%s://%s%s%.*s%s", scheme, base->host, port_part,
                 (int)dir, base->path, clean);
    }
}

/* 0.16.68: checks HTTP URL parsing for query-only URLs, explicit ports,
 * fragments and query-only redirects (all go through the same path builder). */
int tmnf_net_url_parse_self_test(char *log, size_t log_cap) {
    int ok = 1;
    NetUrl u;
    ok &= parse_url("http://example.com?probe=1", &u) &&
          strcmp(u.host, "example.com") == 0 && u.port == 80 && !u.is_https &&
          strcmp(u.path, "/?probe=1") == 0;
    ok &= parse_url("https://example.com:8443/a/b?x=1#frag", &u) &&
          strcmp(u.host, "example.com") == 0 && u.port == 8443 && u.is_https &&
          strcmp(u.path, "/a/b?x=1") == 0;
    ok &= parse_url("http://example.com:8080?x=1", &u) &&
          u.port == 8080 && strcmp(u.path, "/?x=1") == 0;
    ok &= parse_url("http://example.com#frag", &u) &&
          strcmp(u.path, "/") == 0;
    ok &= !parse_url("http://example.com:99999/", &u);
    ok &= !parse_url("ftp://example.com/", &u);
    if (parse_url("http://example.com/dir/file?old=1", &u)) {
        char next[NET_MAX_URL];
        resolve_redirect_url(&u, "?new=2", next, sizeof(next));
        ok &= strcmp(next, "http://example.com/dir/file?new=2") == 0;
        resolve_redirect_url(&u, "next", next, sizeof(next));
        ok &= strcmp(next, "http://example.com/dir/next") == 0;
    } else {
        ok = 0;
    }
    if (log && log_cap > 0u) {
        snprintf(log, log_cap, "TMNFNet URL parse self-test %s", ok ? "PASS" : "FAIL");
    }
    return ok ? 1 : 0;
}

/* ---- HTTP request job ---------------------------------------------------- */

struct TmnfHttpJob {
    pthread_mutex_t mu;
    pthread_cond_t cond;
    int refs;
    int done;
    char *method;
    char *url;
    char *headers;
    uint8_t *body;
    size_t body_len;
    int no_auto_redirect;
    TmnfHttpResult result;
};

void tmnf_net_http_result_free(TmnfHttpResult *res) {
    if (!res) return;
    for (int i = 0; i < res->header_count; i++) {
        free(res->headers[i].name);
        free(res->headers[i].value);
    }
    free(res->body);
    memset(res, 0, sizeof(*res));
}

const char *tmnf_net_http_result_header(const TmnfHttpResult *res, const char *name) {
    if (!res || !name) return NULL;
    for (int i = 0; i < res->header_count; i++) {
        if (strcasecmp(res->headers[i].name, name) == 0) return res->headers[i].value;
    }
    return NULL;
}

static void job_unref(TmnfHttpJob *job) {
    if (!job) return;
    pthread_mutex_lock(&job->mu);
    int refs = --job->refs;
    pthread_mutex_unlock(&job->mu);
    if (refs > 0) return;
    pthread_cond_destroy(&job->cond);
    pthread_mutex_destroy(&job->mu);
    free(job->method);
    free(job->url);
    free(job->headers);
    free(job->body);
    tmnf_net_http_result_free(&job->result);
    free(job);
}

void tmnf_net_http_job_release(TmnfHttpJob *job) {
    job_unref(job);
}

int tmnf_net_http_job_done(TmnfHttpJob *job) {
    if (!job) return 0;
    pthread_mutex_lock(&job->mu);
    int done = job->done;
    pthread_mutex_unlock(&job->mu);
    return done;
}

int tmnf_net_http_job_wait(TmnfHttpJob *job, int timeout_ms) {
    if (!job) return 0;
    pthread_mutex_lock(&job->mu);
    if (!job->done) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        long sec = timeout_ms / 1000;
        long nsec = (long)(timeout_ms % 1000) * 1000000L;
        ts.tv_sec += sec;
        ts.tv_nsec += nsec;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        while (!job->done) {
            int rc = pthread_cond_timedwait(&job->cond, &job->mu, &ts);
            if (rc == ETIMEDOUT) break;
        }
    }
    int done = job->done;
    pthread_mutex_unlock(&job->mu);
    return done;
}

int tmnf_net_http_job_take(TmnfHttpJob *job, TmnfHttpResult *out) {
    if (!job || !out) return 0;
    pthread_mutex_lock(&job->mu);
    if (!job->done) {
        pthread_mutex_unlock(&job->mu);
        return 0;
    }
    *out = job->result;
    memset(&job->result, 0, sizeof(job->result));
    pthread_mutex_unlock(&job->mu);
    return 1;
}

static int net_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return 1;
    }
    return 0;
}

static int net_chunked_complete(const uint8_t *body, size_t len) {
    size_t pos = 0u;
    for (;;) {
        size_t line_end = pos;
        while (line_end + 1u < len && !(body[line_end] == '\r' && body[line_end + 1u] == '\n')) line_end++;
        if (line_end + 1u >= len) return 0;
        char num[32];
        size_t n = line_end - pos;
        if (n >= sizeof(num)) return 0;
        memcpy(num, body + pos, n);
        num[n] = '\0';
        char *semi = strchr(num, ';');
        if (semi) *semi = '\0';
        char *endp = NULL;
        unsigned long long sz = strtoull(num, &endp, 16);
        if (endp == num) return 0;
        pos = line_end + 2u;
        if (sz == 0ull) {
            for (;;) {
                size_t te = pos;
                while (te + 1u < len && !(body[te] == '\r' && body[te + 1u] == '\n')) te++;
                if (te + 1u >= len) return 0;
                if (te == pos) return 1;
                pos = te + 2u;
            }
        }
        if (sz > (unsigned long long)(len - pos)) return 0;
        pos += (size_t)sz;
        if (pos + 1u >= len || body[pos] != '\r' || body[pos + 1u] != '\n') return 0;
        pos += 2u;
    }
}

/* Returns 1 once a complete HTTP response (headers plus any Content-Length
 * body, or a terminal chunk) is in the buffer, so a keep-alive server does
 * not hold the request open until the 15 s socket timeout. */
static int net_response_complete(const NetBuf *b) {
    if (!b || !b->data || b->len == 0u) return 0;
    size_t pos = 0u;
    for (;;) {
        size_t hdr_end = (size_t)-1;
        for (size_t i = pos; i + 3u < b->len; i++) {
            if (b->data[i] == '\r' && b->data[i + 1u] == '\n' &&
                b->data[i + 2u] == '\r' && b->data[i + 3u] == '\n') {
                hdr_end = i;
                break;
            }
        }
        if (hdr_end == (size_t)-1) return 0;
        if (pos + 5u > b->len || strncasecmp((const char *)b->data + pos, "HTTP/", 5u) != 0) return 0;
        const char *line = (const char *)b->data + pos;
        const char *sp = memchr(line, ' ', hdr_end - pos);
        if (!sp) return 0;
        int status = atoi(sp + 1);
        size_t body_start = hdr_end + 4u;
        if (status >= 100 && status < 200 && status != 101) {
            pos = body_start;
            if (pos >= b->len) return 0;
            continue;
        }
        int chunked = 0;
        int has_cl = 0;
        unsigned long long cl = 0ull;
        size_t l = pos;
        while (l < hdr_end) {
            size_t ls = l;
            size_t le = l;
            while (le + 1u < hdr_end && !(b->data[le] == '\r' && b->data[le + 1u] == '\n')) le++;
            size_t len;
            if (le + 1u >= hdr_end) {
                len = hdr_end - l;
                l = hdr_end;
            } else {
                len = le - l;
                l = le + 2u;
            }
            if (len >= 15u && strncasecmp((const char *)b->data + ls, "content-length:", 15u) == 0) {
                char tmp[32];
                size_t n = len - 15u;
                if (n > sizeof(tmp) - 1u) n = sizeof(tmp) - 1u;
                memcpy(tmp, b->data + ls + 15u, n);
                tmp[n] = '\0';
                cl = strtoull(tmp, NULL, 10);
                has_cl = 1;
            } else if (len >= 18u && strncasecmp((const char *)b->data + ls, "transfer-encoding:", 18u) == 0) {
                char tmp[128];
                size_t n = len - 18u;
                if (n > sizeof(tmp) - 1u) n = sizeof(tmp) - 1u;
                memcpy(tmp, b->data + ls + 18u, n);
                tmp[n] = '\0';
                if (net_contains_ci(tmp, "chunked")) chunked = 1;
            }
        }
        if (chunked) return net_chunked_complete(b->data + body_start, b->len - body_start);
        if (has_cl) return (unsigned long long)(b->len - body_start) >= cl;
        if (status == 204 || status == 304) return 1;
        return 0;
    }
}

/* ---- TLS I/O callbacks --------------------------------------------------- */

static int net_entropy(void *ctx, unsigned char *out, size_t len) {
    (void)ctx;
#if defined(__APPLE__)
    arc4random_buf(out, len);
    return 0;
#else
    FILE *fp = fopen("/dev/urandom", "rb");
    if (!fp) return -1;
    size_t got = 0u;
    while (got < len) {
        size_t r = fread(out + got, 1u, len - got, fp);
        if (r == 0u) break;
        got += r;
    }
    fclose(fp);
    return got == len ? 0 : -1;
#endif
}

static int tls_bio_send(void *ctx, const unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    for (;;) {
        ssize_t n = send(fd, buf, len, 0);
        if (n >= 0) return (int)n;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_TIMEOUT;
        return MBEDTLS_ERR_NET_SEND_FAILED;
    }
}

static int tls_bio_recv(void *ctx, unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    for (;;) {
        ssize_t n = recv(fd, buf, len, 0);
        if (n >= 0) return (int)n;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_TIMEOUT;
        return MBEDTLS_ERR_NET_RECV_FAILED;
    }
}

/* ---- HTTP worker --------------------------------------------------------- */

static int net_connect_host(const char *host, int port, int *out_fd,
                            int *err_out, char *err_msg, size_t err_cap) {
    uint32_t ip = tmnf_net_resolve_ipv4(host);
    if (ip == 0u) {
        *err_out = 12007;
        snprintf(err_msg, err_cap, "name not resolved");
        return 0;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        *err_out = 12029;
        snprintf(err_msg, err_cap, "socket creation failed");
        return 0;
    }
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr.s_addr = htonl(ip);
    int rc = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    int connected = 0;
    if (rc == 0) {
        connected = 1;
    } else if (errno == EINPROGRESS || errno == EWOULDBLOCK) {
        uint64_t deadline = net_now_ms() + NET_CONNECT_TIMEOUT_MS;
        for (;;) {
            uint64_t now = net_now_ms();
            if (now >= deadline) {
                *err_out = 12002;
                snprintf(err_msg, err_cap, "connect timeout");
                break;
            }
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, (int)(deadline - now));
            if (pr < 0) {
                if (errno == EINTR) continue;
                *err_out = 12029;
                snprintf(err_msg, err_cap, "connect failed (%d)", errno);
                break;
            }
            if (pr == 0) {
                *err_out = 12002;
                snprintf(err_msg, err_cap, "connect timeout");
                break;
            }
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0) so_err = errno;
            if (so_err != 0) {
                *err_out = so_err == ETIMEDOUT ? 12002 : 12029;
                snprintf(err_msg, err_cap, "connect failed (%d)", so_err);
                break;
            }
            connected = 1;
            break;
        }
    } else {
        int e = errno;
        *err_out = e == ETIMEDOUT ? 12002 : 12029;
        snprintf(err_msg, err_cap, "connect failed (%d)", e);
    }
    if (!connected) {
        close(fd);
        return 0;
    }
    if (flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    struct timeval tv;
    tv.tv_sec = NET_IO_TIMEOUT_SEC;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    *out_fd = fd;
    return 1;
}

static int net_send_all(int fd, const uint8_t *data, size_t len) {
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n;
#ifdef MSG_NOSIGNAL
        n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
#else
        n = send(fd, data + sent, len - sent, 0);
#endif
        if (n > 0) { sent += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        return 0;
    }
    return 1;
}

static int net_recv_all(int fd, NetBuf *out) {
    uint8_t chunk[16384];
    for (;;) {
        ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
        if (n > 0) {
            if (!buf_append(out, chunk, (size_t)n, NET_MAX_RESPONSE_BYTES)) return 0;
            if (net_response_complete(out)) return 1;
            continue;
        }
        if (n == 0) return 1;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return out->len > 0u ? 1 : 0;
        return out->len > 0u ? 1 : 0;
    }
}

static int tls_send_all(mbedtls_ssl_context *ssl, const uint8_t *data, size_t len) {
    size_t sent = 0u;
    while (sent < len) {
        int w = mbedtls_ssl_write(ssl, data + sent, len - sent);
        if (w > 0) { sent += (size_t)w; continue; }
        if (w == MBEDTLS_ERR_SSL_WANT_READ || w == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        return w;
    }
    return 0;
}

static int tls_recv_all(mbedtls_ssl_context *ssl, NetBuf *out) {
    uint8_t chunk[16384];
    for (;;) {
        int r = mbedtls_ssl_read(ssl, chunk, sizeof(chunk));
        if (r > 0) {
            if (!buf_append(out, chunk, (size_t)r, NET_MAX_RESPONSE_BYTES)) return -1;
            if (net_response_complete(out)) return 0;
            continue;
        }
        if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (out->len > 0u) return 0;
        return r;
    }
}

static int http_exchange(const NetUrl *u, const NetBuf *req, NetBuf *raw,
                         int *err_out, char *err_msg, size_t err_cap) {
    int fd = -1;
    if (!net_connect_host(u->host, u->port, &fd, err_out, err_msg, err_cap)) return 0;
    if (!u->is_https) {
        if (!net_send_all(fd, req->data, req->len)) {
            *err_out = 12029;
            snprintf(err_msg, err_cap, "write failed");
            close(fd);
            return 0;
        }
        int r = net_recv_all(fd, raw);
        close(fd);
        if (!r || raw->len == 0u) {
            *err_out = 12030;
            snprintf(err_msg, err_cap, "empty HTTP response");
            return 0;
        }
        return 1;
    }

    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_ctr_drbg_init(&drbg);
    int ret = mbedtls_ctr_drbg_seed(&drbg, net_entropy, NULL,
                                    (const unsigned char *)"tmnf-net", 8u);
    if (ret == 0) {
        ret = mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                          MBEDTLS_SSL_TRANSPORT_STREAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT);
    }
    if (ret == 0) {
        /* Legacy TLS 1.0..1.2 for the 2008 Nadeo master servers; their
         * certificates expired, so verification is off like the relay. */
        mbedtls_ssl_conf_min_version(&conf, MBEDTLS_SSL_MAJOR_VERSION_3,
                                     MBEDTLS_SSL_MINOR_VERSION_1);
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
        mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
        ret = mbedtls_ssl_setup(&ssl, &conf);
    }
    if (ret == 0) {
        mbedtls_ssl_set_hostname(&ssl, u->host);
        mbedtls_ssl_set_bio(&ssl, &fd, tls_bio_send, tls_bio_recv, NULL);
        while ((ret = mbedtls_ssl_handshake(&ssl)) != 0) {
            if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            break;
        }
    }
    if (ret == 0) {
        int w = tls_send_all(&ssl, req->data, req->len);
        if (w != 0) ret = w;
    }
    if (ret == 0) {
        int r = tls_recv_all(&ssl, raw);
        if (r != 0) ret = r;
    }
    if (ret != 0 || raw->len == 0u) {
        char text[96];
        if (ret != 0) {
            mbedtls_strerror(ret, text, sizeof(text));
            *err_out = ret == MBEDTLS_ERR_SSL_TIMEOUT ? 12002 : 12029;
            snprintf(err_msg, err_cap, "TLS error -0x%04X %.60s",
                     (unsigned)(-ret), text);
        } else {
            *err_out = 12030;
            snprintf(err_msg, err_cap, "empty HTTP response");
        }
        mbedtls_ssl_close_notify(&ssl);
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
        mbedtls_ctr_drbg_free(&drbg);
        close(fd);
        return 0;
    }
    mbedtls_ssl_close_notify(&ssl);
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&conf);
    mbedtls_ctr_drbg_free(&drbg);
    close(fd);
    return 1;
}

static int header_skipped_for_request(const char *name) {
    return strcasecmp(name, "host") == 0 ||
           strcasecmp(name, "connection") == 0 ||
           strcasecmp(name, "content-length") == 0 ||
           strcasecmp(name, "accept-encoding") == 0 ||
           strcasecmp(name, "transfer-encoding") == 0 ||
           strcasecmp(name, "expect") == 0;
}

static int build_http_request(NetBuf *req, const char *method, const NetUrl *u,
                              const NetHeaderKV *in_kv, int in_count,
                              const uint8_t *body, size_t body_len) {
    buf_init(req);
    if (!buf_appendf(req, 1024u * 1024u, "%s %s HTTP/1.1\r\n",
                     (method && *method) ? method : "GET", u->path)) return 0;
    int default_port = u->is_https ? 443 : 80;
    if (u->port != default_port) {
        if (!buf_appendf(req, 1024u * 1024u, "Host: %s:%d\r\n", u->host, u->port)) return 0;
    } else {
        if (!buf_appendf(req, 1024u * 1024u, "Host: %s\r\n", u->host)) return 0;
    }
    int has_ua = 0;
    for (int i = 0; i < in_count; i++) {
        if (strcasecmp(in_kv[i].name, "user-agent") == 0) has_ua = 1;
        if (header_skipped_for_request(in_kv[i].name)) continue;
        if (!buf_appendf(req, 1024u * 1024u, "%s: %s\r\n", in_kv[i].name, in_kv[i].value)) return 0;
    }
    if (!has_ua) {
        if (!buf_append_str(req, "User-Agent: GameBox\r\n", 1024u * 1024u)) return 0;
    }
    if (!buf_append_str(req, "Accept-Encoding: identity\r\nConnection: close\r\n", 1024u * 1024u)) {
        return 0;
    }
    if (body_len > 0u) {
        if (!buf_appendf(req, 1024u * 1024u, "Content-Length: %zu\r\n", body_len)) return 0;
    }
    if (!buf_append_str(req, "\r\n", 1024u * 1024u)) return 0;
    if (body_len > 0u && body) {
        if (!buf_append(req, body, body_len, 1024u * 1024u + body_len)) return 0;
    }
    return 1;
}

static int decode_chunked(const uint8_t *in, size_t in_len, uint8_t **out, size_t *out_len) {
    NetBuf b;
    buf_init(&b);
    size_t pos = 0u;
    while (pos < in_len) {
        size_t line_end = pos;
        while (line_end + 1u < in_len && !(in[line_end] == '\r' && in[line_end + 1u] == '\n')) line_end++;
        if (line_end + 1u >= in_len) break;
        char num[32];
        size_t nlen = line_end - pos;
        if (nlen >= sizeof(num)) nlen = sizeof(num) - 1u;
        memcpy(num, in + pos, nlen);
        num[nlen] = '\0';
        char *semi = strchr(num, ';');
        if (semi) *semi = '\0';
        char *endp = NULL;
        unsigned long long chunk_sz = strtoull(num, &endp, 16);
        if (endp == num) break;
        pos = line_end + 2u;
        if (chunk_sz == 0ull) break;
        size_t take = chunk_sz > (unsigned long long)(in_len - pos) ? in_len - pos : (size_t)chunk_sz;
        if (!buf_append(&b, in + pos, take, NET_MAX_RESPONSE_BYTES)) break;
        pos += take;
        if (pos + 1u < in_len && in[pos] == '\r' && in[pos + 1u] == '\n') pos += 2u;
    }
    *out = b.data;
    *out_len = b.len;
    return 1;
}

/* Parses one HTTP response from raw; for 1xx responses returns 1 with
 * *consumed set to the bytes of that interim response and *is_final = 0. */
static int parse_http_response(const uint8_t *raw, size_t raw_len, int *is_final,
                               size_t *consumed, int *status, char status_text[64],
                               NetHeaderKV *kv, int *kv_count,
                               const uint8_t **body_ptr, size_t *body_avail) {
    *is_final = 0;
    *consumed = 0u;
    *kv_count = 0;
    size_t hdr_end = (size_t)-1;
    for (size_t i = 0u; i + 3u < raw_len; i++) {
        if (raw[i] == '\r' && raw[i + 1u] == '\n' && raw[i + 2u] == '\r' && raw[i + 3u] == '\n') {
            hdr_end = i;
            break;
        }
    }
    if (hdr_end == (size_t)-1) return 0;
    if (hdr_end < 12u || strncasecmp((const char *)raw, "HTTP/", 5u) != 0) return 0;
    const char *text = (const char *)raw;
    const char *line_end = NULL;
    for (size_t i = 0u; i + 1u < raw_len; i++) {
        if (raw[i] == '\r' && raw[i + 1u] == '\n') { line_end = text + i; break; }
    }
    if (!line_end) return 0;
    const char *sp = memchr(text, ' ', (size_t)(line_end - text));
    if (!sp) return 0;
    *status = atoi(sp + 1);
    const char *st = sp + 1;
    while (st < line_end && *st != ' ') st++;
    if (st < line_end) st++;
    size_t stlen = (size_t)(line_end - st);
    if (stlen >= 64u) stlen = 63u;
    memcpy(status_text, st, stlen);
    status_text[stlen] = '\0';
    const char *hdr_start = line_end + 2;
    size_t hdr_len = hdr_end > (size_t)(hdr_start - text) ? hdr_end - (size_t)(hdr_start - text) : 0u;
    char *block = (char *)malloc(hdr_len + 1u);
    if (!block) return 0;
    memcpy(block, hdr_start, hdr_len);
    block[hdr_len] = '\0';
    *kv_count = parse_header_block(block, kv, NET_MAX_HEADER_KV);
    free(block);
    if (*status >= 100 && *status < 200 && *status != 101) {
        *consumed = hdr_end + 4u;
        return 1;
    }
    *is_final = 1;
    *consumed = hdr_end + 4u;
    *body_ptr = raw + hdr_end + 4u;
    *body_avail = raw_len - (hdr_end + 4u);
    return 1;
}

static void job_set_result_error(TmnfHttpResult *res, int err, const char *msg) {
    res->ok = 0;
    res->status = 0;
    res->error = err;
    snprintf(res->error_msg, sizeof(res->error_msg), "%s", msg ? msg : "");
}

static void http_job_run(TmnfHttpJob *job) {
    TmnfHttpResult *res = &job->result;
    memset(res, 0, sizeof(*res));
    NetHeaderKV *in_kv = (NetHeaderKV *)calloc(NET_MAX_HEADER_KV, sizeof(NetHeaderKV));
    if (!in_kv) {
        job_set_result_error(res, 12029, "out of memory");
        return;
    }
    int in_count = parse_header_block(job->headers, in_kv, NET_MAX_HEADER_KV);
    char *cur_url = strdup(job->url ? job->url : "");
    char *cur_method = strdup((job->method && job->method[0]) ? job->method : "GET");
    const uint8_t *cur_body = job->body;
    size_t cur_body_len = job->body_len;
    if (!cur_url || !cur_method) {
        job_set_result_error(res, 12029, "out of memory");
        free(cur_url);
        free(cur_method);
        free(in_kv);
        return;
    }
    for (int attempt = 0; attempt < NET_MAX_ATTEMPTS; attempt++) {
        NetUrl u;
        if (!parse_url(cur_url, &u)) {
            job_set_result_error(res, 12005, "invalid URL");
            break;
        }
        NetBuf req;
        if (!build_http_request(&req, cur_method, &u, in_kv, in_count, cur_body, cur_body_len)) {
            buf_free(&req);
            job_set_result_error(res, 12029, "request too large");
            break;
        }
        NetBuf raw;
        buf_init(&raw);
        int err = 0;
        char err_msg[160];
        err_msg[0] = '\0';
        if (!http_exchange(&u, &req, &raw, &err, err_msg, sizeof(err_msg))) {
            job_set_result_error(res, err ? err : 12029, err_msg);
            buf_free(&raw);
            buf_free(&req);
            break;
        }
        buf_free(&req);

        NetHeaderKV *kv = (NetHeaderKV *)calloc(NET_MAX_HEADER_KV, sizeof(NetHeaderKV));
        if (!kv) {
            job_set_result_error(res, 12029, "out of memory");
            buf_free(&raw);
            break;
        }
        int final_ok = 0;
        int redirect = 0;
        char location[NET_MAX_URL];
        location[0] = '\0';
        size_t pos = 0u;
        for (;;) {
            int is_final = 0;
            size_t consumed = 0u;
            int status = 0;
            char status_text[64];
            status_text[0] = '\0';
            int kv_count = 0;
            const uint8_t *body_ptr = NULL;
            size_t body_avail = 0u;
            if (!parse_http_response(raw.data + pos, raw.len - pos, &is_final, &consumed,
                                     &status, status_text, kv, &kv_count,
                                     &body_ptr, &body_avail)) {
                job_set_result_error(res, 12152, "malformed HTTP response");
                break;
            }
            if (!is_final) {
                pos += consumed;
                if (pos >= raw.len) {
                    job_set_result_error(res, 12152, "malformed HTTP response");
                    break;
                }
                continue;
            }
            res->status = status;
            snprintf(res->status_text, sizeof(res->status_text), "%s", status_text);
            snprintf(res->final_url, sizeof(res->final_url), "%s", cur_url);
            int chunked = 0;
            const char *te = kv_find(kv, kv_count, "transfer-encoding");
            if (te && net_contains_ci(te, "chunked")) chunked = 1;
            uint8_t *decoded = NULL;
            size_t decoded_len = 0u;
            if (chunked) {
                decode_chunked(body_ptr, body_avail, &decoded, &decoded_len);
            } else {
                const char *cl = kv_find(kv, kv_count, "content-length");
                size_t take = body_avail;
                if (cl && *cl) {
                    char *endp = NULL;
                    unsigned long long want = strtoull(cl, &endp, 10);
                    if (endp != cl && want < (unsigned long long)take) take = (size_t)want;
                }
                if (take > 0u) {
                    decoded = (uint8_t *)malloc(take);
                    if (!decoded) take = 0u;
                    else memcpy(decoded, body_ptr, take);
                }
                decoded_len = take;
            }
            for (int i = 0; i < kv_count && res->header_count < TMNF_NET_MAX_HEADERS; i++) {
                res->headers[res->header_count].name = strdup(kv[i].name);
                res->headers[res->header_count].value = strdup(kv[i].value);
                if (res->headers[res->header_count].name &&
                    res->headers[res->header_count].value) {
                    res->header_count++;
                } else {
                    free(res->headers[res->header_count].name);
                    free(res->headers[res->header_count].value);
                }
            }
            res->body = decoded;
            res->body_len = decoded_len;
            res->error = 0;
            res->ok = 1;
            final_ok = 1;
            if (!job->no_auto_redirect && attempt + 1 < NET_MAX_ATTEMPTS &&
                (status == 301 || status == 302 || status == 303 ||
                 status == 307 || status == 308)) {
                const char *loc = kv_find(kv, kv_count, "location");
                if (loc && *loc) {
                    snprintf(location, sizeof(location), "%s", loc);
                    redirect = 1;
                }
            }
            break;
        }
        free(kv);
        if (redirect) {
            char next_url[NET_MAX_URL];
            resolve_redirect_url(&u, location, next_url, sizeof(next_url));
            if (strcasecmp(next_url, cur_url) == 0) {
                /* A redirect to the same URL: keep the response. */
                buf_free(&raw);
                break;
            }
            int parsed_status = res->status;
            int change_to_get = 0;
            if (parsed_status == 303) {
                change_to_get = strcasecmp(cur_method, "HEAD") != 0;
            } else if (parsed_status == 301 || parsed_status == 302) {
                change_to_get = strcasecmp(cur_method, "POST") == 0;
            }
            /* Drop the interim response before the next attempt. */
            tmnf_net_http_result_free(res);
            buf_free(&raw);
            char *next_copy = strdup(next_url);
            if (!next_copy) {
                job_set_result_error(res, 12029, "out of memory");
                break;
            }
            free(cur_url);
            cur_url = next_copy;
            if (change_to_get) {
                free(cur_method);
                cur_method = strdup("GET");
                cur_body = NULL;
                cur_body_len = 0u;
                if (!cur_method) {
                    job_set_result_error(res, 12029, "out of memory");
                    break;
                }
            }
            continue;
        }
        buf_free(&raw);
        (void)final_ok;
        break;
    }
    free(cur_url);
    free(cur_method);
    free(in_kv);
    if (!res->ok && res->error == 0) job_set_result_error(res, 12029, "request failed");
}

static void *http_worker(void *arg) {
    TmnfHttpJob *job = (TmnfHttpJob *)arg;
    tmnf_net_global_init();
    http_job_run(job);
    pthread_mutex_lock(&job->mu);
    job->done = 1;
    pthread_cond_broadcast(&job->cond);
    pthread_mutex_unlock(&job->mu);
    job_unref(job);
    return NULL;
}

TmnfHttpJob *tmnf_net_http_start(const char *method, const char *url,
                                 const char *headers, const uint8_t *body, size_t body_len,
                                 int no_auto_redirect) {
    tmnf_net_global_init();
    TmnfHttpJob *job = (TmnfHttpJob *)calloc(1u, sizeof(TmnfHttpJob));
    if (!job) return NULL;
    pthread_mutex_init(&job->mu, NULL);
    pthread_cond_init(&job->cond, NULL);
    job->refs = 2;
    job->no_auto_redirect = no_auto_redirect ? 1 : 0;
    job->method = strdup((method && method[0]) ? method : "GET");
    job->url = strdup(url ? url : "");
    job->headers = headers ? strdup(headers) : NULL;
    int alloc_ok = job->method && job->url && (!headers || job->headers);
    if (body && body_len > 0u) {
        job->body = (uint8_t *)malloc(body_len);
        if (job->body) {
            memcpy(job->body, body, body_len);
            job->body_len = body_len;
        } else {
            alloc_ok = 0;
        }
    }
    if (!alloc_ok) {
        job_set_result_error(&job->result, 12029, "out of memory");
        job->done = 1;
        job_unref(job);
        return job;
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 1024u * 1024u);
    pthread_t th;
    int rc = pthread_create(&th, &attr, http_worker, job);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        job_set_result_error(&job->result, 12029, "async thread failed");
        pthread_mutex_lock(&job->mu);
        job->done = 1;
        pthread_cond_broadcast(&job->cond);
        pthread_mutex_unlock(&job->mu);
        job_unref(job);
    }
    return job;
}
