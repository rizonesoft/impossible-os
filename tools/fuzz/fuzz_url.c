/* Check that HTTP URLs pack identically in both storage modes. */
#include "kernel/net/http.h"
#include "kernel/errno.h"
#include <assert.h>
#include <string.h>

static void check_clear(const struct url *u)
{
    assert(!u->scheme && !u->host && !u->path && !u->query && !u->port && !u->https);
}

/* Check the pointers before dereferencing them, including in-place results. */
static size_t check_layout(const struct url *u, const char *buf, size_t capacity)
{
    const char *fields[] = {u->scheme, u->host, u->path, u->query};
    size_t used = 0;
    for (size_t i = 0; i < (u->query ? 4u : 3u); ++i) {
        assert(used < capacity && fields[i] == buf + used);
        const char *end = memchr(buf + used, 0, capacity - used);
        assert(end);
        used = (size_t)(end - buf) + 1;
    }
    return used;
}

static void check_match(const struct url *u, const char *buf, size_t need,
                        const struct url *expected, const char *packed)
{
    assert(u->port == expected->port && u->https == expected->https);
    assert(!!u->query == !!expected->query);
    assert(check_layout(u, buf, need) == need);
    assert(!memcmp(buf, packed, need));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!size || size > 4400)
        return 0;
    const uint8_t *nul = memchr(data, 0, size);
    if (nul)
        size = (size_t)(nul - data);

    /* Give ASan a boundary at the terminator and at each separate capacity. */
    char input[size + 1], packed[size + 1], same[size + 1];
    memcpy(input, data, size);
    input[size] = 0;
    memcpy(same, input, sizeof(input));
    memset(packed, 0xa5, sizeof(packed));
    struct url a = {input, input, 1, input, input, 1}, b = a;
    int rc = url_parse(input, packed, sizeof(packed), &a);
    assert(url_parse(same, same, sizeof(same), &b) == rc);
    if (rc) {
        assert(rc == -EINVAL && !memcmp(input, same, sizeof(input)));
        check_clear(&a);
        check_clear(&b);
        for (size_t i = 0; i < sizeof(packed); ++i)
            assert((uint8_t)packed[i] == 0xa5);
        return 0;
    }

    const struct url expected = a;
    size_t need = check_layout(&expected, packed, sizeof(packed));
    check_match(&b, same, need, &expected, packed);
    assert(need > 1 && need <= sizeof(input));
    char small[need - 1], exact[need];
    memcpy(small, input, sizeof(small));
    memcpy(same, input, sizeof(input));
    assert(url_parse(input, small, sizeof(small), &a) == -EINVAL);
    assert(url_parse(same, same, sizeof(small), &b) == -EINVAL);
    check_clear(&a);
    check_clear(&b);
    assert(!memcmp(input, small, sizeof(small)));
    assert(!memcmp(input, same, sizeof(same)));
    assert(url_parse(input, exact, need, &a) == 0);
    assert(url_parse(same, same, need, &b) == 0);
    check_match(&a, exact, need, &expected, packed);
    check_match(&b, same, need, &expected, packed);
    assert(!memcmp(same + need, input + need, sizeof(input) - need));
    return 0;
}
