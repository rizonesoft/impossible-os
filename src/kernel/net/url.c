/* Allocation-free HTTP URL parsing. Validate before packing the strings. */
#include "kernel/net/http.h"
#include "kernel/errno.h"
#include "libc/string.h"

static int decimal(char c)
{
    return c >= '0' && c <= '9';
}

static int alpha(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int hex_digit(char c)
{
    return decimal(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* DNS labels, including an optional terminal root dot. */
static int valid_host(const char *p, const char *end)
{
    if (p == end || end - p > 253)
        return 0;
    while (p < end) {
        const char *label = p;
        while (p < end && (alpha(*p) || decimal(*p) || *p == '-'))
            ++p;
        if (p == label || p - label > 63 || *label == '-' || p[-1] == '-')
            return 0;
        if (p < end && *p++ != '.')
            return 0;
    }
    return 1;
}

static int ipv4_tail(const char *p, const char *end)
{
    for (int i = 0; i < 4; ++i) {
        if (i && (p == end || *p++ != '.'))
            return 0;
        const char *start = p;
        int octet = 0;
        while (p < end && decimal(*p)) {
            octet = octet * 10 + (*p++ - '0');
            if (octet > 255 || (p - start > 1 && *start == '0'))
                return 0;
        }
        if (start == p)
            return 0;
    }
    return p == end;
}

static int valid_ipv6(const char *p, const char *end)
{
    int groups = 0, compressed = 0;
    if (end - p >= 2 && p[0] == ':' && p[1] == ':') {
        p += 2;
        compressed = 1;
    }
    while (p < end) {
        const char *start = p;
        while (p < end && hex_digit(*p))
            ++p;
        if (p == start || p - start > 4)
            return 0;
        if (p < end && *p == '.') {
            if (!ipv4_tail(start, end))
                return 0;
            groups += 2;
            break;
        }
        ++groups;
        if (p == end)
            break;
        if (*p++ != ':' || p == end)
            return 0;
        if (*p == ':') {
            if (compressed)
                return 0;
            compressed = 1;
            ++p;
        }
    }
    return compressed ? groups < 8 : groups == 8;
}

/* Keep escapes encoded. Delimiters are recognized only in the raw input. */
static int valid_component(const char *p, const char *end)
{
    while (p < end) {
        char c = *p++;
        if (c == '%') {
            if (end - p < 2 || !hex_digit(p[0]) || !hex_digit(p[1]))
                return 0;
            p += 2;
        } else if (!alpha(c) && !decimal(c) && !strchr("-._~!$&'()*+,;=:@/?", c)) {
            return 0;
        }
    }
    return 1;
}

static char *pack(char **dst, const char *src, size_t len)
{
    char *start = *dst;
    memmove(start, src, len);
    start[len] = '\0';
    *dst += len + 1;
    return start;
}

int url_parse(const char *input, char *buf, size_t buf_len, struct url *out)
{
    if (!out)
        return -EINVAL;
    *out = (struct url){0};
    if (!input || !buf)
        return -EINVAL;

    const char *p = input;
    for (const char *s = "http"; *s; ++s, ++p)
        if (*p != *s && *p != *s - 'a' + 'A')
            return -EINVAL;
    int secure = *p == 's' || *p == 'S';
    if (secure)
        ++p;
    if (strncmp(p, "://", 3))
        return -EINVAL;
    p += 3;

    const char *host = p, *host_end;
    if (*p == '[') {
        host = ++p;
        host_end = strchr(p, ']');
        if (!host_end || host_end - host > 45 || !valid_ipv6(host, host_end))
            return -EINVAL;
        p = host_end + 1;
    } else {
        while (*p && *p != ':' && *p != '/' && *p != '?' && *p != '#')
            ++p;
        host_end = p;
        if (!valid_host(host, host_end))
            return -EINVAL;
    }
    unsigned port = secure ? 443 : 80;
    if (*p == ':') {
        ++p;
        port = 0;
        while (decimal(*p)) {
            port = port * 10 + (*p++ - '0');
            if (port > 65535)
                return -EINVAL;
        }
        if (!port)
            return -EINVAL;
    }
    if (*p && *p != '/' && *p != '?' && *p != '#')
        return -EINVAL;

    const char *path = p;
    while (*p && *p != '?' && *p != '#')
        ++p;
    size_t path_len = (size_t)(p - path);
    if (path_len > 2048 || !valid_component(path, p))
        return -EINVAL;
    if (!path_len) {
        path = "/";
        path_len = 1;
    }
    const char *query = 0;
    size_t query_len = 0;
    if (*p == '?') {
        query = ++p;
        while (*p && *p != '#')
            ++p;
        query_len = (size_t)(p - query);
        if (query_len > 2048 || !valid_component(query, p))
            return -EINVAL;
    }
    if (*p == '#' && !valid_component(p + 1, p + strlen(p)))
        return -EINVAL;

    /* Replacing :// with one NUL saves two bytes, enough to terminate
     * the host and insert a default slash even when input aliases buf. */
    size_t scheme_len = secure ? 5 : 4;
    size_t host_len = (size_t)(host_end - host);
    size_t need = scheme_len + host_len + path_len + 3 + (query ? query_len + 1 : 0);
    if (need > buf_len)
        return -EINVAL;
    out->scheme = pack(&buf, secure ? "https" : "http", scheme_len);
    out->host = pack(&buf, host, host_len);
    out->path = pack(&buf, path, path_len);
    if (query)
        out->query = pack(&buf, query, query_len);
    out->https = (uint8_t)secure;
    out->port = (uint16_t)port;
    return 0;
}
