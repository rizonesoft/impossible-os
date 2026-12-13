/* HTTP client URL components. */
#pragma once

#include "kernel/types.h"

struct url {
    char *scheme;
    char *host;
    uint16_t port;
    char *path;
    char *query;
    uint8_t https;
};

/* Parse a NUL-terminated HTTP(S) URL. The strings live in buf until the
 * caller reuses it. buf may equal input, otherwise storage must be disjoint.
 * strlen(input)+1 always suffices. Host omits IPv6 brackets. Path and query
 * retain escapes. A missing query is NULL, an empty query is "".
 * On -EINVAL, out is cleared and buf is unchanged. */
int url_parse(const char *input, char *buf, size_t buf_len, struct url *out);

static inline int url_is_https(const struct url *url)
{
    return url->https;
}
