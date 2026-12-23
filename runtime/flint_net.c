#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <limits.h>
#include <time.h>
// v0.0.20 PORT: POSIX sockets vs Winsock2. MinGW provides the BSD headers, so
// this branch only triggers for MSVC-style toolchains (_WIN32 without the
// POSIX socket headers). Link Windows programs with -lws2_32.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <errno.h> // EINVAL/ENOMEM/etc. (socket errors use WSAGetLastError)
#else
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>
#endif

// Socket compat layer: SOCKET handles are 64-bit on Win64 but int-like on// POSIX. The Flint API carries them as int64_t with -1 = invalid on both
// (INVALID_SOCKET is (SOCKET)~0, which reads back as -1).
#ifdef _WIN32
typedef SOCKET flint_sock_t;
#define FLINT_SOCK_INVALID INVALID_SOCKET
#define FLINT_SOCK_CLOSE closesocket
#define FLINT_SEND_FLAGS 0
#define FLINT_SOCK_ERR() WSAGetLastError()
#define FLINT_SOCK_EINTR WSAEINTR
static int flint_sock_init(void) {
    static LONG done = 0;
    if (InterlockedCompareExchange(&done, 1, 0) == 0) {
        WSADATA w;
        if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return -1;
    }
    return 0;
}
#else
typedef int flint_sock_t;
#define FLINT_SOCK_INVALID (-1)
#define FLINT_SOCK_CLOSE close
#define FLINT_SEND_FLAGS MSG_NOSIGNAL
#define FLINT_SOCK_ERR() errno
#define FLINT_SOCK_EINTR EINTR
static int flint_sock_init(void) { return 0; }
#endif

// MSVC's errno.h lacks some POSIX codes MinGW provides; map to Winsock's.
#ifdef _WIN32
#ifndef ECONNREFUSED
#define ECONNREFUSED WSAECONNREFUSED
#endif
#ifndef EPROTO
#define EPROTO WSAEPROTONOSUPPORT
#endif
#endif

// noreturn must be visible here too: without it the compiler (and static
// analyzers) assume control continues after a panic, which turns every
// "free-then-panic" cleanup path into a phantom double free.
extern void flint_panic(const char* msg) __attribute__((cold, noreturn));
extern int64_t flint_g_err;
extern void flint_set_err(int64_t err);

static void flint_safe_free(void* ptr)
{
    if (ptr) free(ptr);
}

static char* flint_strdup(const char* s)
{
    if (!s) return NULL;
    size_t len = strlen(s);
    char* copy = (char*)malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, s, len + 1);
    return copy;
}

int64_t flint_tcp_connect(const char* host, int64_t port)
{
    if (!host || port < 0 || port > 65535) {
        flint_set_err(EINVAL);
        return -1;
    }
    if (flint_sock_init() != 0) {
        flint_set_err(EIO); // init failure; EIO exists on every platform
        return -1;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%" PRId64, port);

    struct addrinfo* result = NULL;
    int gai_err = getaddrinfo(host, port_str, &hints, &result);
    if (gai_err != 0 || !result) {
        flint_set_err(gai_err);
        return -1;
    }

    flint_sock_t fd = FLINT_SOCK_INVALID;
    struct addrinfo* rp;
    for (rp = result; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd == FLINT_SOCK_INVALID) continue;

        if (connect(fd, rp->ai_addr, (int)rp->ai_addrlen) == 0) break;

        FLINT_SOCK_CLOSE(fd);
        fd = FLINT_SOCK_INVALID;
    }

    freeaddrinfo(result);

    if (fd == FLINT_SOCK_INVALID) {
        int e = FLINT_SOCK_ERR();
        flint_set_err(e ? e : ECONNREFUSED);
        return -1;
    }

    return (int64_t)fd;
}

int64_t flint_tcp_listen(int64_t port)
{
    if (port < 0 || port > 65535) {
        flint_set_err(EINVAL);
        return -1;
    }
    if (flint_sock_init() != 0) {
        flint_set_err(EIO);
        return -1;
    }

    flint_sock_t fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd == FLINT_SOCK_INVALID) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd == FLINT_SOCK_INVALID) {
            flint_set_err(FLINT_SOCK_ERR());
            return -1;
        }
    }

    int opt = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt)) < 0) {
        FLINT_SOCK_CLOSE(fd);
        flint_set_err(FLINT_SOCK_ERR());
        return -1;
    }

    struct sockaddr_in6 addr6;
    memset(&addr6, 0, sizeof(addr6));
    addr6.sin6_family = AF_INET6;
    addr6.sin6_port = htons((uint16_t)port);
    addr6.sin6_addr = in6addr_any;

    if (bind(fd, (struct sockaddr*)&addr6, sizeof(addr6)) < 0) {
        struct sockaddr_in addr4;
        memset(&addr4, 0, sizeof(addr4));
        addr4.sin_family = AF_INET;
        addr4.sin_port = htons((uint16_t)port);
        addr4.sin_addr.s_addr = INADDR_ANY;

        if (bind(fd, (struct sockaddr*)&addr4, sizeof(addr4)) < 0) {
            FLINT_SOCK_CLOSE(fd);
            flint_set_err(FLINT_SOCK_ERR());
            return -1;
        }
    }

    if (listen(fd, SOMAXCONN) < 0) {
        FLINT_SOCK_CLOSE(fd);
        flint_set_err(FLINT_SOCK_ERR());
        return -1;
    }

    return (int64_t)fd;
}

int64_t flint_tcp_accept(int64_t server_fd)
{
    flint_sock_t sfd = (flint_sock_t)server_fd;
    if (server_fd < 0) {
        flint_set_err(EINVAL);
        return -1;
    }

    struct sockaddr_storage addr;
#ifdef _WIN32
    int addrlen = sizeof(addr);
#else
    socklen_t addrlen = sizeof(addr);
#endif
    flint_sock_t client_fd = accept(sfd, (struct sockaddr*)&addr, &addrlen);
    if (client_fd == FLINT_SOCK_INVALID) {
        flint_set_err(FLINT_SOCK_ERR());
        return -1;
    }

    return (int64_t)client_fd;
}

int64_t flint_tcp_send(int64_t fd, const char* data, int64_t len)
{
    flint_sock_t sfd = (flint_sock_t)fd;
    if (fd < 0 || !data || len < 0) {
        flint_set_err(EINVAL);
        return -1;
    }

    int64_t total_sent = 0;
    while (total_sent < len) {
        const char* buf = data + total_sent;
        // Winsock takes int lengths; chunk for both APIs (also avoids
        // size_t->int truncation on huge sends).
        size_t remain = (size_t)(len - total_sent);
        if (remain > (size_t)INT_MAX) remain = (size_t)INT_MAX;
        int64_t n = (int64_t)send(sfd, buf, (int)remain, FLINT_SEND_FLAGS);
        if (n < 0) {
            int e = FLINT_SOCK_ERR();
            if (e == FLINT_SOCK_EINTR) continue;
            flint_set_err(e);
            return -1;
        }
        total_sent += n;
    }

    return total_sent;
}

char* flint_tcp_recv(int64_t fd, int64_t max_len)
{
    flint_sock_t sfd = (flint_sock_t)fd;
    if (fd < 0 || max_len < 0) {
        flint_set_err(EINVAL);
        return NULL;
    }
    if (max_len == 0) {
        char* buf = (char*)malloc(1);
        if (!buf) {
            flint_set_err(ENOMEM);
            return NULL;
        }
        buf[0] = '\0';
        return buf;
    }

    size_t cap = (size_t)max_len;
    char* buf = (char*)malloc(cap + 1);
    if (!buf) {
        flint_set_err(ENOMEM);
        return NULL;
    }

    int64_t n = (int64_t)recv(sfd, buf, cap > (size_t)INT_MAX ? INT_MAX : (int)cap, FLINT_SEND_FLAGS);
    if (n < 0) {
        flint_set_err(FLINT_SOCK_ERR());
        free(buf);
        return NULL;
    }

    buf[n] = '\0';
    return buf;
}

char* flint_tcp_recv_all(int64_t fd, int64_t max_len)
{
    int sfd = (int)fd;
    if (sfd < 0 || max_len < 0) {
        flint_set_err(EINVAL);
        return NULL;
    }
    if (max_len == 0) {
        char* buf = (char*)malloc(1);
        if (!buf) {
            flint_set_err(ENOMEM);
            return NULL;
        }
        buf[0] = '\0';
        return buf;
    }

    size_t cap = (size_t)max_len;
    char* buf = (char*)malloc(cap + 1);
    if (!buf) {
        flint_set_err(ENOMEM);
        return NULL;
    }

    int64_t total = 0;
    while (total < (int64_t)cap) {
        char* ptr = buf + total;
        size_t remain = cap - (size_t)total;
        if (remain > (size_t)INT_MAX) remain = (size_t)INT_MAX;
        int64_t n = (int64_t)recv(sfd, ptr, (int)remain, FLINT_SEND_FLAGS);
        if (n < 0) {
            int e = FLINT_SOCK_ERR();
            if (e == FLINT_SOCK_EINTR) continue;
            flint_set_err(e);
            free(buf);
            return NULL;
        }
        if (n == 0) break;
        total += n;
    }

    buf[total] = '\0';
    return buf;
}

void flint_tcp_close(int64_t fd)
{
    flint_sock_t sfd = (flint_sock_t)fd;
    if (fd >= 0 && sfd != FLINT_SOCK_INVALID) {
        FLINT_SOCK_CLOSE(sfd);
    }
}

int64_t flint_tcp_set_timeout(int64_t fd, int64_t timeout_ms)
{
    flint_sock_t sfd = (flint_sock_t)fd;
    if (fd < 0 || timeout_ms < 0) {
        flint_set_err(EINVAL);
        return -1;
    }

#ifdef _WIN32
    // Winsock takes milliseconds as a DWORD, not struct timeval.
    DWORD ms = timeout_ms > (int64_t)INFINITE ? INFINITE : (DWORD)timeout_ms;
    if (setsockopt(sfd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&ms, sizeof(ms)) < 0) {
        flint_set_err(FLINT_SOCK_ERR());
        return -1;
    }
#else
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    if (setsockopt(sfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        flint_set_err(errno);
        return -1;
    }
#endif

    return 0;
}

char* flint_dns_resolve(const char* hostname)
{
    if (!hostname) {
        flint_set_err(EINVAL);
        return NULL;
    }
    // Winsock requires WSAStartup even for name resolution.
    if (flint_sock_init() != 0) {
        flint_set_err(EIO);
        return NULL;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* result = NULL;
    int gai_err = getaddrinfo(hostname, NULL, &hints, &result);
    if (gai_err != 0 || !result) {
        flint_set_err(gai_err);
        return NULL;
    }

    char ip[INET6_ADDRSTRLEN];
    ip[0] = '\0';

    struct addrinfo* rp;
    for (rp = result; rp; rp = rp->ai_next) {
        void* addr = NULL;
        if (rp->ai_family == AF_INET) {
            struct sockaddr_in* sa = (struct sockaddr_in*)rp->ai_addr;
            addr = &sa->sin_addr;
        } else if (rp->ai_family == AF_INET6) {
            struct sockaddr_in6* sa = (struct sockaddr_in6*)rp->ai_addr;
            addr = &sa->sin6_addr;
        } else {
            continue;
        }

        if (inet_ntop(rp->ai_family, addr, ip, sizeof(ip))) {
            break;
        }
    }

    freeaddrinfo(result);

    if (ip[0] == '\0') {
        flint_set_err(EAI_NONAME);
        return NULL;
    }

    return flint_strdup(ip);
}

typedef struct {
    char host[256];
    int64_t port;
    char path[1024];
    int tls; /* https:// was requested; the transfer goes through libcurl */
} ParsedURL;

/* --- HTTPS through libcurl -------------------------------------------------
 *
 * Plain HTTP still uses the socket path above. For TLS we hand the whole
 * transfer to the platform's libcurl, which already links the system TLS stack.
 * Two deliberate choices:
 *
 *   * Weak symbols. flint_blas.c uses the same trick for OpenBLAS: if libcurl is
 *     absent the object still links and https reports a clear error instead of
 *     the compiler failing to build.
 *   * No way to disable certificate verification. A runtime that offers an
 *     "insecure" switch teaches every user to turn it off.
 */
typedef void CURL;
extern CURL* curl_easy_init(void) __attribute__((weak));
extern int curl_easy_setopt(CURL*, int, ...) __attribute__((weak));
extern int curl_easy_perform(CURL*) __attribute__((weak));
extern int curl_easy_getinfo(CURL*, int, ...) __attribute__((weak));
extern void curl_easy_cleanup(CURL*) __attribute__((weak));
extern const char* curl_easy_strerror(int) __attribute__((weak));
extern void* curl_slist_append(void*, const char*) __attribute__((weak));
extern void curl_slist_free_all(void*) __attribute__((weak));

typedef void CURLU;
extern CURLU* curl_url(void) __attribute__((weak));
extern int curl_url_set(CURLU*, int, const char*, unsigned int) __attribute__((weak));
extern int curl_url_get(const CURLU*, int, char**, unsigned int) __attribute__((weak));
extern void curl_url_cleanup(CURLU*) __attribute__((weak));
extern void curl_free(void*) __attribute__((weak));
extern time_t curl_getdate(const char*, const time_t*) __attribute__((weak));

#define CURLUPART_URL 0
#define CURLUPART_HOST 5
#define CURLUPART_PATH 7
#define CURLOPT_CURLU 10282
#define CURLOPT_SUPPRESS_CONNECT_HEADERS 265
#define CURLINFO_REDIRECT_URL 0x10001f
#define CURLOPT_HTTPHEADER 10023
#define CURLOPT_COOKIE 10022
#define CURLOPT_COOKIEFILE 10031
#define CURLOPT_HEADERFUNCTION 20079
#define CURLOPT_HEADERDATA 10029

/* The HTTP status of the last successful request, so a caller can tell 404
 * from 200 without parsing anything. */
static long g_last_http_status = 0;
static char g_last_http_location[1024];
long flint_http_status(void) { return g_last_http_status; }
const char* flint_http_location(void) { return g_last_http_location; }

/* Prism's bounded, in-memory jar. Domain may name the issuing host, but
 * cannot widen its scope: we do not have a public suffix list on all builds. */
#define FLINT_COOKIE_CAP 2048
typedef struct {
    char host[256], path[1024], pair[FLINT_COOKIE_CAP];
    size_t name_len;
    int secure;
    double expires; /* zero for a session cookie */
} FlintCookie;

static FlintCookie g_cookies[32];
static int g_prism_cookies;
int64_t flint_http_enable_cookies(void)
{
    g_prism_cookies = 1;
    return 0;
}

static int cookie_equal(const char* a, const char* b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
    }
    return 1;
}

static void cookie_trim(char** start, char** end)
{
    while (*start < *end && (**start == ' ' || **start == '\t')) ++*start;
    while (*end > *start && ((*end)[-1] == ' ' || (*end)[-1] == '\t')) --*end;
    **end = '\0';
}

static void cookie_store(const char* host, const char* path, int tls,
                         const char* header, size_t len)
{
    if (!host || !path || path[0] != '/' || strlen(host) >= sizeof g_cookies[0].host ||
        !len || len >= FLINT_COOKIE_CAP) return;
    char value[FLINT_COOKIE_CAP];
    memcpy(value, header, len);
    value[len] = '\0';
    /* Accept only a complete header field; never truncate attributes or
     * allow bytes that can escape a Cookie request header. */
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)value[i];
        if ((c < 32 && c != '\t') || c >= 127) return;
    }

    char* next = strchr(value, ';');
    char* pair = value;
    char* end = next ? next++ : value + len;
    cookie_trim(&pair, &end);
    char* eq = strchr(pair, '=');
    if (!eq || eq == pair) return;
    for (char* p = pair; p < eq; p++) {
        if ((unsigned char)*p <= 32 || strchr("()<>@,;:\\\"/[]?={}", *p)) return;
    }
    for (char* p = eq + 1; *p; p++) {
        if ((unsigned char)*p <= 32 || *p == ',' || *p == '\\') return;
    }

    const char* last_slash = strrchr(path, '/');
    size_t default_len = last_slash == path ? 1u : (size_t)(last_slash - path);
    const char* scope = path;
    size_t scope_len = default_len;
    int secure = 0, domain = 0, max_age = 0;
    double now = (double)time(NULL), expires = 0, age_expiry = 0;
    while (next) {
        char* attr = next;
        next = strchr(attr, ';');
        end = next ? next++ : attr + strlen(attr);
        cookie_trim(&attr, &end);
        char* arg = strchr(attr, '=');
        char* attr_end = arg ? arg++ : end;
        cookie_trim(&attr, &attr_end);
        if (arg) cookie_trim(&arg, &end);
        size_t n = strlen(attr);
        if (n == 6 && cookie_equal(attr, "Secure", n)) {
            secure = 1;
        } else if (n == 6 && cookie_equal(attr, "Domain", n)) {
            domain = 1;
            if (!arg) return;
            if (*arg == '.') arg++;
            if (strlen(arg) != strlen(host) || !cookie_equal(arg, host, strlen(host))) return;
        } else if (n == 4 && cookie_equal(attr, "Path", n)) {
            scope = arg && *arg == '/' ? arg : path;
            scope_len = scope == path ? default_len : strlen(scope);
        } else if (n == 7 && arg && cookie_equal(attr, "Max-Age", n)) {
            char* tail;
            long long seconds = strtoll(arg, &tail, 10);
            if (tail != arg && !*tail) {
                max_age = 1;
                age_expiry = seconds <= 0 ? -1 : now + (double)seconds;
            }
        } else if (n == 7 && arg && cookie_equal(attr, "Expires", n)) {
            /* Without libcurl's date parser, fail closed for absolute expiry. */
            time_t date = curl_getdate ? curl_getdate(arg, NULL) : (time_t)-1;
            expires = date > 0 ? (double)date : -1;
        }
    }
    if (max_age) expires = age_expiry;
    if ((secure && !tls) || scope_len >= sizeof g_cookies[0].path) return;
    if ((strncmp(pair, "__Secure-", 9) == 0 && !secure) ||
        (strncmp(pair, "__Host-", 7) == 0 &&
         (!secure || domain || scope == path || scope_len != 1))) return;

    size_t name_len = (size_t)(eq - pair);
    FlintCookie* slot = NULL;
    for (size_t i = 0; i < sizeof g_cookies / sizeof g_cookies[0]; i++) {
        FlintCookie* c = &g_cookies[i];
        if (c->pair[0] && c->expires && c->expires <= now) c->pair[0] = 0;
        if (!c->pair[0]) {
            if (!slot) slot = c;
        } else if (strlen(c->host) == strlen(host) && cookie_equal(c->host, host, strlen(host)) &&
                   strlen(c->path) == scope_len && !memcmp(c->path, scope, scope_len) &&
                   c->name_len == name_len && !memcmp(c->pair, pair, name_len)) {
            if (c->secure && !tls) return;
            slot = c;
            break;
        }
    }
    if (!slot) return;
    if (expires && expires <= now) {
        slot->pair[0] = 0;
        return;
    }
    strcpy(slot->host, host);
    memcpy(slot->path, scope, scope_len);
    slot->path[scope_len] = 0;
    strcpy(slot->pair, pair);
    slot->name_len = name_len;
    slot->secure = secure;
    slot->expires = expires;
}

static void cookie_select(char* out, const char* host, const char* path, int tls)
{
    out[0] = 0;
    if (!g_prism_cookies || !host || !path) return;
    size_t used = 0, host_len = strlen(host), path_len = strlen(path);
    double now = (double)time(NULL);
    for (size_t i = 0; i < sizeof g_cookies / sizeof g_cookies[0]; i++) {
        const FlintCookie* c = &g_cookies[i];
        if (!c->pair[0] || (c->secure && !tls) || (c->expires && c->expires <= now) ||
            strlen(c->host) != host_len || !cookie_equal(c->host, host, host_len)) continue;
        size_t n = strlen(c->path);
        if (path_len < n || memcmp(path, c->path, n) ||
            (path_len > n && c->path[n - 1] != '/' && path[n] != '/')) continue;
        size_t len = strlen(c->pair);
        if (used + (used ? 2 : 0) + len >= FLINT_COOKIE_CAP) continue;
        if (used) {
            memcpy(out + used, "; ", 2);
            used += 2;
        }
        memcpy(out + used, c->pair, len + 1);
        used += len;
    }
}

static void flint_extract_header(const char* raw, const char* name,
                                 char* out, size_t cap)
{
    out[0] = 0;
    size_t name_len = strlen(name);
    const char* p = raw;
    while (p && *p) {
        const char* line = p;
        const char* nl = strchr(line, '\n');
        if (!nl) break;
        size_t len = (size_t)(nl - line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ' ||
                           line[len - 1] == '\t')) {
            len--;
        }
        if (len == 0) break; /* end of headers */
        if (len > name_len && line[name_len] == ':') {
            size_t i = 0;
            int match = 1;
            while (i < name_len) {
                if (tolower((unsigned char)line[i]) !=
                    tolower((unsigned char)name[i])) {
                    match = 0;
                    break;
                }
                i++;
            }
            if (match) {
                const char* v = line + name_len + 1;
                const char* end = line + len;
                while (v < end && (*v == ' ' || *v == '\t')) v++;
                size_t vlen = (size_t)(end - v);
                if (vlen >= cap) vlen = cap - 1;
                memcpy(out, v, vlen);
                out[vlen] = 0;
                return;
            }
        }
        p = nl + 1;
    }
}

#define CURLOPT_URL 10002
#define CURLOPT_WRITEFUNCTION 20011
#define CURLOPT_WRITEDATA 10001
#define CURLOPT_FOLLOWLOCATION 52
#define CURLOPT_MAXREDIRS 68
#define CURLOPT_TIMEOUT_MS 155
#define CURLOPT_CONNECTTIMEOUT_MS 156
#define CURLOPT_SSL_VERIFYPEER 64
#define CURLOPT_SSL_VERIFYHOST 81
#define CURLOPT_NOSIGNAL 99
#define CURLOPT_USERAGENT 10018
#define CURLOPT_POSTFIELDS 10015
#define CURLOPT_POSTFIELDSIZE 60
#define CURLINFO_RESPONSE_CODE 0x200002

/* Response bodies are bounded: a runtime that can be made to allocate without
 * limit is a footgun on a phone. */
#define FLINT_CURL_MAX_BODY (8u * 1024u * 1024u)

typedef struct {
    char* data;
    size_t len;
    size_t cap;
    int overflow;
} CurlSink;

static size_t flint_curl_write(void* chunk, size_t size, size_t count, void* user)
{
    CurlSink* sink = (CurlSink*)user;
    size_t total = size * count;
    if (sink->overflow) return 0;
    if (sink->len + total + 1 > sink->cap) {
        sink->overflow = 1;
        return 0; /* aborts the transfer */
    }
    memcpy(sink->data + sink->len, chunk, total);
    sink->len += total;
    sink->data[sink->len] = 0;
    return total;
}

typedef struct {
    char* host;
    char* path;
} CurlCookieScope;

static size_t flint_curl_header(char* line, size_t size, size_t count, void* user)
{
    CurlCookieScope* scope = (CurlCookieScope*)user;
    size_t len = size * count;
    size_t total = len;
    if (len > 11 && cookie_equal(line, "Set-Cookie:", 11)) {
        while (len > 11 && (line[len - 1] == '\r' || line[len - 1] == '\n')) len--;
        cookie_store(scope->host, scope->path, 1, line + 11, len - 11);
    }
    return total;
}

/* Returns the response body (caller frees with flint_str_free) or NULL, with
 * the reason in flint_get_error(). */
static char* flint_https_request(const char* url, const char* content_type,
                                 const char* body, int64_t timeout_ms)
{
    if (!curl_easy_init || !curl_easy_setopt || !curl_easy_perform ||
        !curl_easy_getinfo || !curl_easy_cleanup) {
        flint_set_err(ENOSYS);
        return NULL; /* libcurl not present on this device */
    }
    if (timeout_ms < 100) timeout_ms = 100;

    CurlSink sink;
    sink.cap = FLINT_CURL_MAX_BODY;
    sink.len = 0;
    sink.overflow = 0;
    sink.data = (char*)malloc(sink.cap);
    if (!sink.data) { flint_set_err(ENOMEM); return NULL; }
    sink.data[0] = 0;

    CURL* h = curl_easy_init();
    if (!h) { free(sink.data); flint_set_err(ENOMEM); return NULL; }

    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, flint_curl_write);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &sink);
    if (!g_prism_cookies) {
        curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(h, CURLOPT_MAXREDIRS, 5L);
        curl_easy_setopt(h, CURLOPT_COOKIEFILE, "");
    }
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, (long)timeout_ms);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, (long)timeout_ms);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_USERAGENT, "flint/0.0.23");
    /* For Prism, each transfer is one hop. Use libcurl's own parsed host
     * and normalized path so cookie scope and the wire destination agree. */
    CURLU* target = NULL;
    CurlCookieScope scope = {0};
    char cookies[FLINT_COOKIE_CAP];
    if (g_prism_cookies && curl_url && curl_url_set && curl_url_get &&
        curl_url_cleanup && curl_free) {
        target = curl_url();
        if (target && !curl_url_set(target, CURLUPART_URL, url, 0) &&
            !curl_url_get(target, CURLUPART_HOST, &scope.host, 0) &&
            !curl_url_get(target, CURLUPART_PATH, &scope.path, 0) &&
            !curl_easy_setopt(h, CURLOPT_CURLU, target) &&
            !curl_easy_setopt(h, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L)) {
            cookie_select(cookies, scope.host, scope.path, 1);
            if (cookies[0]) curl_easy_setopt(h, CURLOPT_COOKIE, cookies);
            if (!curl_easy_setopt(h, CURLOPT_HEADERDATA, &scope)) {
                curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, flint_curl_header);
            }
        }
    }
    void* list = NULL;
    if (body) {
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
        if (content_type && curl_slist_append) {
            /* A real header list, not a placeholder: curl needs slist entries
             * for headers, and inventing one silently drops the header. */
            char header[256];
            int n = snprintf(header, sizeof header, "Content-Type: %s", content_type);
            if (n > 0 && n < (int)sizeof header) {
                if (curl_slist_free_all) {
                    list = curl_slist_append(NULL, header);
                    if (list) curl_easy_setopt(h, CURLOPT_HTTPHEADER, list);
                }
            }
        }
    }

    long status = 0;
    int rc = curl_easy_perform(h);
    if (rc == 0) {
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
        if (g_prism_cookies && status >= 300 && status < 400) {
            char* redirect = NULL;
            if (!curl_easy_getinfo(h, CURLINFO_REDIRECT_URL, &redirect) && redirect &&
                strlen(redirect) < sizeof g_last_http_location) {
                strcpy(g_last_http_location, redirect);
            }
        }
    }
    curl_easy_cleanup(h);
    if (list) curl_slist_free_all(list);
    if (scope.host) curl_free(scope.host);
    if (scope.path) curl_free(scope.path);
    if (target) curl_url_cleanup(target);
    if (rc != 0) {
        const char* msg = curl_easy_strerror ? curl_easy_strerror(rc) : "libcurl error";
        flint_set_err(EIO);
        if (msg) fprintf(stderr, "flint: https error: %s\n", msg);
        free(sink.data);
        return NULL;
    }

    if (sink.overflow) {
        /* Refuse rather than hand back a silently shortened document. */
        free(sink.data);
        flint_set_err(EFBIG);
        return NULL;
    }
    g_last_http_status = status;
    if ((status < 200 || status >= 300) &&
        !(g_prism_cookies && status >= 300 && status < 400)) {
        free(sink.data);
        flint_set_err(EIO);
        return NULL;
    }
    return sink.data;
}

static bool parse_http_url(const char* url, ParsedURL* out)
{
    if (!url || !out || strpbrk(url, " \t\r\n")) return false;

    memset(out, 0, sizeof(ParsedURL));
    out->port = 80;
    out->path[0] = '/';
    out->path[1] = '\0';

    const char* p = url;

    if (strncmp(p, "http://", 7) == 0) {
        p += 7;
    } else if (strncmp(p, "https://", 8) == 0) {
        // TLS is handled by libcurl below; the socket path stays plain HTTP.
        p += 8;
        out->tls = 1;
    } else {
        return false;
    }

    const char* host_start = p;

    while (*p && *p != '/' && *p != ':' && *p != '?' && *p != '#') p++;
    const char* host_end = p;

    size_t host_len = (size_t)(host_end - host_start);
    if (host_len == 0 || host_len >= sizeof(out->host)) return false;
    memcpy(out->host, host_start, host_len);
    out->host[host_len] = '\0';

    if (*p == ':') {
        p++;
        char* end = NULL;
        long port = strtol(p, &end, 10);
        if (end == p || port <= 0 || port > 65535) return false;
        out->port = (int64_t)port;
        p = end;
    }

    if (*p && *p != '/' && *p != '?' && *p != '#') return false;
    if (*p == '/') {
        size_t i = 0;
        while (*p && *p != '#' && i < sizeof(out->path) - 1) {
            out->path[i++] = *p++;
        }
        out->path[i] = '\0';
    } else if (*p == '?') {
        out->path[0] = '/';
        size_t i = 1;
        while (*p && *p != '#' && i < sizeof(out->path) - 1) {
            out->path[i++] = *p++;
        }
        out->path[i] = '\0';
    }

    return true;
}

static void socket_cookie_path(const ParsedURL* url, char* path)
{
    size_t n = strcspn(url->path, "?");
    memcpy(path, url->path, n);
    path[n] = 0;
}

static void socket_cookie_line(const ParsedURL* url, char* line, size_t cap)
{
    char cookies[FLINT_COOKIE_CAP], path[sizeof url->path];
    socket_cookie_path(url, path);
    cookie_select(cookies, url->host, path, 0);
    if (cookies[0]) snprintf(line, cap, "Cookie: %s\r\n", cookies);
    else line[0] = 0;
}

static char* recv_http_response(int64_t fd, int64_t timeout_ms, const ParsedURL* url)
{
    if (timeout_ms > 0) {
        flint_tcp_set_timeout(fd, timeout_ms);
    }

    size_t cap = 4096;
    size_t len = 0;
    char* raw = (char*)malloc(cap);
    if (!raw) {
        flint_set_err(ENOMEM);
        return NULL;
    }

    flint_sock_t sock = (flint_sock_t)fd;
    while (true) {
        if (len + 1 >= cap) {
            cap *= 2;
            char* tmp = (char*)realloc(raw, cap);
            if (!tmp) {
                flint_set_err(ENOMEM);
                free(raw);
                return NULL;
            }
            raw = tmp;
        }

        size_t want = cap - len - 1;
        if (want > (size_t)INT_MAX) want = (size_t)INT_MAX;
        int64_t n = (int64_t)recv(sock, raw + len, (int)want, FLINT_SEND_FLAGS);
        if (n < 0) {
            int e = FLINT_SOCK_ERR();
            if (e == FLINT_SOCK_EINTR) continue;
            flint_set_err(e);
            free(raw);
            return NULL;
        }
        if (n == 0) break;
        len += (size_t)n;
    }

    raw[len] = '\0';
    g_last_http_location[0] = '\0';

    /* Plain HTTP previously left flint_http_status() at its old value (or 0),
     * so a caller could not distinguish 200 from 404. Parse the status line
     * before stripping headers; the HTTPS/libcurl path already sets it. */
    if (strncmp(raw, "HTTP/", 5) == 0) {
        const char* sp = strchr(raw, ' ');
        if (sp) {
            char* endp = NULL;
            long code = strtol(sp + 1, &endp, 10);
            if (endp != sp + 1 && code >= 100 && code <= 999) {
                g_last_http_status = code;
            }
        }
    }

    if (g_last_http_status >= 300 && g_last_http_status < 400) {
        flint_extract_header(raw, "Location", g_last_http_location,
                             sizeof g_last_http_location);
    }
    const char* sep = strstr(raw, "\r\n\r\n");
    if (!sep) sep = strstr(raw, "\n\n");
    if (!sep) {
        free(raw);
        flint_set_err(EPROTO);
        return NULL;
    }

    if (g_prism_cookies && g_last_http_status >= 200) {
        char path[sizeof url->path];
        socket_cookie_path(url, path);
        for (const char* p = strchr(raw, '\n'); p && p < sep;) {
            const char* line = p + 1;
            p = strchr(line, '\n');
            if (!p) break;
            const char* end = p;
            if (end > line && end[-1] == '\r') end--;
            if (end - line > 11 && cookie_equal(line, "Set-Cookie:", 11)) {
                cookie_store(url->host, path, 0, line + 11, (size_t)(end - line - 11));
            }
        }
    }

    const char* body_start;
    if (sep[0] == '\r') {
        body_start = sep + 4;
    } else {
        body_start = sep + 2;
    }

    size_t body_len = len - (size_t)(body_start - raw);
    char* body = (char*)malloc(body_len + 1);
    if (!body) {
        flint_set_err(ENOMEM);
        free(raw);
        return NULL;
    }

    memcpy(body, body_start, body_len);
    body[body_len] = '\0';

    free(raw);
    return body;
}

char* flint_http_get(const char* url, int64_t timeout_ms)
{
    g_last_http_status = 0;
    g_last_http_location[0] = '\0';
    if (!url) {
        flint_set_err(EINVAL);
        return NULL;
    }

    ParsedURL purl;
    if (!parse_http_url(url, &purl)) {
        flint_set_err(EINVAL);
        return NULL;
    }

    /* TLS goes to libcurl; the socket path below is plain HTTP only. */
    if (purl.tls) return flint_https_request(url, NULL, NULL, timeout_ms);

    int64_t fd = flint_tcp_connect(purl.host, purl.port);
    if (fd < 0) return NULL;

    char request[4096];
    char cookie_line[2100];
    socket_cookie_line(&purl, cookie_line, sizeof cookie_line);
    int req_len = snprintf(request, sizeof(request),
        "GET %s HTTP/1.0\r\n"
        "Host: %s\r\n"
        "%s"
        "Connection: close\r\n"
        "\r\n",
        purl.path, purl.host, cookie_line);

    if (req_len < 0 || (size_t)req_len >= sizeof(request)) {
        flint_tcp_close(fd);
        flint_set_err(ENOSPC);
        return NULL;
    }

    int64_t sent = flint_tcp_send(fd, request, (int64_t)req_len);
    if (sent < 0) {
        flint_tcp_close(fd);
        return NULL;
    }

    char* body = recv_http_response(fd, timeout_ms, &purl);
    flint_tcp_close(fd);
    return body;
}

char* flint_http_post(const char* url, const char* content_type, const char* body, int64_t timeout_ms)
{
    g_last_http_status = 0;
    g_last_http_location[0] = '\0';
    if (!url || !content_type || !body) {
        flint_set_err(EINVAL);
        return NULL;
    }

    ParsedURL purl;
    if (!parse_http_url(url, &purl)) {
        flint_set_err(EINVAL);
        return NULL;
    }

    /* TLS goes to libcurl; the socket path below is plain HTTP only. */
    if (purl.tls) return flint_https_request(url, content_type, body, timeout_ms);

    int64_t fd = flint_tcp_connect(purl.host, purl.port);
    if (fd < 0) return NULL;

    int64_t body_len = (int64_t)strlen(body);

    char request[8192];
    char cookie_line[2100];
    socket_cookie_line(&purl, cookie_line, sizeof cookie_line);
    int req_len = snprintf(request, sizeof(request),
        "POST %s HTTP/1.0\r\n"
        "Host: %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %" PRId64 "\r\n"
        "%s"
        "Connection: close\r\n"
        "\r\n",
        purl.path, purl.host, content_type, body_len, cookie_line);

    if (req_len < 0 || (size_t)req_len >= sizeof(request)) {
        flint_tcp_close(fd);
        flint_set_err(ENOSPC);
        return NULL;
    }

    if (flint_tcp_send(fd, request, (int64_t)req_len) < 0) {
        flint_tcp_close(fd);
        return NULL;
    }

    if (flint_tcp_send(fd, body, body_len) < 0) {
        flint_tcp_close(fd);
        return NULL;
    }

    char* resp = recv_http_response(fd, timeout_ms, &purl);
    flint_tcp_close(fd);
    return resp;
}
