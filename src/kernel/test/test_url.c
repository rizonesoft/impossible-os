/* HTTP client URL components and caller storage. */
#include "kernel/test/test.h"
#include "kernel/net/http.h"
#include "kernel/errno.h"
#include "libc/string.h"

static void test_url_components(void)
{
    struct url u;
    char buf[96];
    TEST_ASSERT(url_parse("http://example.com/path?q=1", buf, sizeof(buf), &u) == 0 &&
                !strcmp(u.scheme, "http") && !strcmp(u.host, "example.com") &&
                u.port == 80 && !url_is_https(&u) && !strcmp(u.path, "/path") &&
                u.query && !strcmp(u.query, "q=1"), "HTTP example.com port 80 /path q=1");
    TEST_ASSERT(url_parse("https://[::1]:8443/", buf, sizeof(buf), &u) == 0 &&
                !strcmp(u.host, "::1") && u.port == 8443 && url_is_https(&u) &&
                !strcmp(u.path, "/") && !u.query, "HTTPS ::1 port 8443");
    TEST_ASSERT(url_parse("http://example.com:8080/path?q=1#frag", buf, sizeof(buf), &u) == 0 &&
                !strcmp(u.host, "example.com") && u.port == 8080 && !strcmp(u.path, "/path") &&
                u.query && !strcmp(u.query, "q=1"), "explicit HTTP port with fragment removed");
    TEST_ASSERT(url_parse("https://[::1]/", buf, sizeof(buf), &u) == 0 &&
                !strcmp(u.host, "::1") && u.port == 443 && url_is_https(&u),
                "IPv6 HTTPS default port");
    char same[] = "HtTpS://a?x=%23?y#ignored";
    TEST_ASSERT(url_parse(same, same, sizeof(same), &u) == 0 &&
                !strcmp(u.scheme, "https") && u.port == 443 && !strcmp(u.path, "/") &&
                u.query && !strcmp(u.query, "x=%23?y"), "in-place empty path and raw query");
    TEST_ASSERT(url_parse("http://a:65535/a%2Fb?#p", buf, sizeof(buf), &u) == 0 &&
                u.port == 65535 && !strcmp(u.path, "/a%2Fb") && u.query && !*u.query,
                "empty query differs from absent query");
    TEST_ASSERT(url_parse("http://[::ffff:192.0.2.1]", buf, sizeof(buf), &u) == 0 &&
                !strcmp(u.host, "::ffff:192.0.2.1"), "embedded IPv4");
    TEST_ASSERT(url_parse("https://[1:2:3:4:5:6:7:8]#x", buf, sizeof(buf), &u) == 0 &&
                !strcmp(u.path, "/") && !u.query, "eight IPv6 groups");
}

static int result_clear(const struct url *u)
{
    return !u->scheme && !u->host && !u->path && !u->query && !u->port && !u->https;
}

static void test_url_alias(void)
{
    static const char original[] = "https://example.com/long/path?query=long";
    static const char malformed[] = "https://example.com/long/path?query=%2";
    char text[sizeof(original)];
    struct url u;
    /* Drop two slashes and add one terminator between host and path. */
    size_t need = sizeof(original) - 1;
    memcpy(text, original, sizeof(original));
    TEST_ASSERT(url_parse(text, text, need, &u) == 0 &&
                !strcmp(u.scheme, "https") && !strcmp(u.host, "example.com") &&
                u.port == 443 && url_is_https(&u) && !strcmp(u.path, "/long/path") &&
                u.query && !strcmp(u.query, "query=long"), "overlapping copies at exact capacity");
    memcpy(text, original, sizeof(original));
    TEST_ASSERT(url_parse(text, text, need - 1, &u) == -EINVAL && result_clear(&u) &&
                !memcmp(text, original, sizeof(original)), "short aliased buffer preserved");
    memcpy(text, malformed, sizeof(malformed));
    u = (struct url){text, text, 443, text, text, 1};
    TEST_ASSERT(url_parse(text, text, sizeof(text), &u) == -EINVAL && result_clear(&u) &&
                !memcmp(text, malformed, sizeof(malformed)), "malformed aliased input preserved");
}

static void test_url_limits(void)
{
    static char src[4400], dst[4400];
    struct url u;
    char tiny[11] = "123456789X";
    TEST_ASSERT(url_parse("http://a", tiny, 8, &u) == -EINVAL && !u.host &&
                !strcmp(tiny, "123456789X"), "short buffer untouched");
    TEST_ASSERT(url_parse("http://a", tiny, 9, &u) == 0 && !strcmp(u.path, "/") &&
                tiny[9] == 'X', "exact capacity includes default slash and terminator");
    strcpy(src, "http://");
    memset(src + 7, 'a', 253);
    src[70] = src[134] = src[198] = '.';
    src[260] = '/';
    memset(src + 261, 'b', 2047);
    src[2308] = '?';
    memset(src + 2309, '?', 2048);
    src[4357] = 0;
    TEST_ASSERT(url_parse(src, dst, sizeof(dst), &u) == 0 && strlen(u.host) == 253 &&
                strlen(u.path) == 2048 && u.query && strlen(u.query) == 2048,
                "maximum host, path and query");
    strcpy(src + 4354, "%23");
    TEST_ASSERT(url_parse(src, dst, sizeof(dst), &u) == 0 && u.query &&
                !strcmp(u.query + 2045, "%23"), "escape ends at query limit");
    strcpy(src + 4354, "c%23");
    TEST_ASSERT(url_parse(src, dst, sizeof(dst), &u) == -EINVAL, "escape crosses query limit");
    strcpy(src + 4354, "cccc");
    TEST_ASSERT(url_parse(src, dst, sizeof(dst), &u) == -EINVAL, "query too long");
    src[2308] = 'b';
    src[2309] = 0;
    TEST_ASSERT(url_parse(src, dst, sizeof(dst), &u) == -EINVAL, "path too long");
    src[260] = 'a';
    src[261] = 0;
    TEST_ASSERT(url_parse(src, dst, sizeof(dst), &u) == -EINVAL, "host too long");
}

static void test_url_invalid(void)
{
    static const char *const invalid[] = {
        "", "ftp://a", "http:/", "http://", "http:///a", "http://a:",
        "http://a:0", "http://a:65536", "http://a:1x", "http://a:-1",
        "http://a@b", "http://a..b", "http://-a", "http://a\\b",
        "http://::1", "http://[]", "http://[123]", "http://[::1",
        "http://[::1]x", "http://[1::2::3]", "http://[:::]",
        "http://[1:2:3:4:5:6:7:8::]", "http://[::ffff:192.0.2.256]",
        "http://a/b c", "http://a/?q=\r\n", "http://a/%", "http://a/?%2z",
        "http://a/#%2", "http://a/#x#y"
    };
    char buf[64];
    struct url u;
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        u = (struct url){buf, buf, 443, buf, buf, 1};
        strcpy(buf, invalid[i]);
        TEST_ASSERT(url_parse(buf, buf, sizeof(buf), &u) == -EINVAL && result_clear(&u) &&
                    !strcmp(buf, invalid[i]), "invalid URL clears result and preserves input");
    }
    TEST_ASSERT(url_parse(0, buf, sizeof(buf), &u) == -EINVAL &&
                url_parse("http://a", 0, sizeof(buf), &u) == -EINVAL &&
                url_parse("http://a", buf, sizeof(buf), 0) == -EINVAL, "null arguments");
}

void test_register_url(void)
{
    test_suite_register_cat("HTTP URL components", test_url_components, TEST_CAT_IPC);
    test_suite_register_cat("HTTP URL aliasing", test_url_alias, TEST_CAT_IPC);
    test_suite_register_cat("HTTP URL length limits", test_url_limits, TEST_CAT_IPC);
    test_suite_register_cat("HTTP URL invalid inputs", test_url_invalid, TEST_CAT_IPC);
}
