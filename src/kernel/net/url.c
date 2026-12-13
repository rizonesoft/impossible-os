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
    if (p == end)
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
enum component { PATH, QUERY, FRAGMENT };

static const char *scan_component(const char *p, enum component kind, size_t remaining)
{
    static const uint8_t punctuation[256] = {
        ['-'] = 1, ['.'] = 1, ['_'] = 1, ['~'] = 1, ['!'] = 1, ['$'] = 1,
        ['&'] = 1, ['\''] = 1, ['('] = 1, [')'] = 1, ['*'] = 1, ['+'] = 1,
        [','] = 1, [';'] = 1, ['='] = 1, [':'] = 1, ['@'] = 1, ['/'] = 1, ['?'] = 1
    };
    if (kind != FRAGMENT && remaining > 2048)
        remaining = 2048;
    while (*p && !(kind == PATH && *p == '?') && !(kind != FRAGMENT && *p == '#')) {
        if (!remaining)
            return 0;
        --remaining;
        char c = *p++;
        if (c == '%') {
            if (remaining < 2 || !hex_digit(p[0]) || !hex_digit(p[1]))
                return 0;
            remaining -= 2;
            p += 2;
        } else if (!alpha(c) && !decimal(c) && !punctuation[(uint8_t)c]) {
            return 0;
        }
    }
    return p;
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

    /* Reserve one host byte, the default slash and three terminators. */
    size_t scheme_len = secure ? 5 : 4;
    if (buf_len < scheme_len + 5)
        return -EINVAL;
    size_t host_budget = buf_len - scheme_len - 4;
    const char *host = p, *host_end;
    if (*p == '[') {
        host = ++p;
        while (*p && *p != ']') {
            if (p - host == 45 || (size_t)(p - host) == host_budget)
                return -EINVAL;
            ++p;
        }
        host_end = p;
        if (!*p || !valid_ipv6(host, host_end))
            return -EINVAL;
        p = host_end + 1;
    } else {
        while (*p && *p != ':' && *p != '/' && *p != '?' && *p != '#') {
            if (p - host == 253 || (size_t)(p - host) == host_budget)
                return -EINVAL;
            ++p;
        }
        host_end = p;
        if (!valid_host(host, host_end))
            return -EINVAL;
    }
    size_t host_len = (size_t)(host_end - host);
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

    size_t available = buf_len - scheme_len - host_len - 3;
    const char *path = p;
    p = scan_component(path, PATH, available);
    if (!p)
        return -EINVAL;
    size_t path_len = (size_t)(p - path);
    if (!path_len) {
        path = "/";
        path_len = 1;
    }
    const char *query = 0;
    size_t query_len = 0;
    if (*p == '?') {
        if (available <= path_len)
            return -EINVAL;
        query = p + 1;
        p = scan_component(query, QUERY, available - path_len - 1);
        if (!p)
            return -EINVAL;
        query_len = (size_t)(p - query);
    }

    /* Replacing :// with one NUL saves two bytes, enough to terminate
     * the host and insert a default slash even when input aliases buf. */
    size_t need = scheme_len + host_len + path_len + 3 + (query ? query_len + 1 : 0);
    if (need > buf_len)
        return -EINVAL;
    if (*p == '#' && !scan_component(p + 1, FRAGMENT, (size_t)-1))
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
