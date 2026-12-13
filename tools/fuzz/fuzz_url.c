/* Check that ordinary HTTP URLs pack identically in both storage modes. */
#include "kernel/net/http.h"
#include "kernel/errno.h"
#include <assert.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!size || size > 4400)
        return 0;
    char input[4401], packed[4401], same[4401];
    memcpy(input, data, size);
    input[size] = 0;
    memcpy(same, input, size + 1);

    struct url a, b;
    int rc = url_parse(input, packed, size + 1, &a);
    assert(url_parse(same, same, size + 1, &b) == rc);
    if (rc) {
        assert(rc == -EINVAL && !memcmp(input, same, size + 1));
        return 0;
    }

    assert(a.port == b.port && a.https == b.https);
    assert(!strcmp(a.scheme, b.scheme) && !strcmp(a.host, b.host));
    assert(!strcmp(a.path, b.path) && !!a.query == !!b.query);
    if (a.query)
        assert(!strcmp(a.query, b.query));

    size_t need = strlen(a.scheme) + strlen(a.host) + strlen(a.path) + 3;
    if (a.query)
        need += strlen(a.query) + 1;
    memcpy(same, input, size + 1);
    assert(url_parse(same, same, need - 1, &b) == -EINVAL);
    assert(!memcmp(input, same, size + 1));
    assert(url_parse(same, same, need, &b) == 0);
    assert(!memcmp(same, packed, need));
    return 0;
}
