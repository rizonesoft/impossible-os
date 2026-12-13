<!-- docs: covers=todo/07-networking/TODO-03-http-tls.md sources=src/libs/PROVENANCE.md,Makefile,src/libs/mbedtls/include/mbedtls/mbedtls_config.h,include/kernel/csprng.h,include/kernel/crypto/sha256.h,src/kernel/net/url.c,include/kernel/net/http.h reviewed=2026-12-13 order=3 -->
# HTTP, HTTPS and TLS

## What is it?

This roadmap builds the web client layer: a URL parser, HTTP GET and POST, `wget` and `curl` commands, TLS through Mbed TLS, a store of trusted root certificates, HTTPS, and a pool of reusable connections. It is the foundation for the web browser, the email client, update downloads and anything else that talks to a server on the internet. Only the URL parser runs in Impossible OS today. The Mbed TLS source is already in the tree but is not compiled, and HTTP needs the TCP connections and sockets that earlier roadmaps have not built yet. The URL parser is in the kernel; the other seven sections are unstarted.

## How does it work?

**What exists.** Four pieces are in place:

- **A URL parser**: `url_parse()` in [`http.h`](../../include/kernel/net/http.h), implemented in [`url.c`](../../src/kernel/net/url.c). It accepts `http://` and `https://` URLs (the scheme in any letter case), a DNS host name or a bracketed IPv6 literal, an optional port from 1 to 65535, and a path and a query of up to 2,048 bytes each. It never allocates: it copies the parts as NUL-terminated strings into a buffer the caller passes, which may be the input string itself (parsing in place) or separate storage that does not overlap it, and `strlen(input) + 1` bytes always suffice. The scheme comes back in lower case, the port defaults to 80 or 443, the host omits the IPv6 brackets, an empty path becomes `/`, the path and query keep their percent escapes, a missing query is `NULL` and an empty one is `""`, and a fragment is checked and then dropped. `url_is_https()` reports which scheme was parsed.
- **Mbed TLS 3.6.2**, vendored unmodified in `src/libs/mbedtls/` and recorded in [`PROVENANCE.md`](../../src/libs/PROVENANCE.md) and the credits file. It is dual-licensed Apache-2.0 or GPL-2.0-or-later, both compatible with this project's GPL-3.0-only licence. The [`Makefile`](../../Makefile) excludes it from the kernel build, and its [`mbedtls_config.h`](../../src/libs/mbedtls/include/mbedtls/mbedtls_config.h) is still the stock upstream configuration, which enables the hosted networking and timing modules a freestanding kernel cannot use. The freestanding port is owned by [Kernel Libraries](../kernel/kernel-libraries.md) and is not finished.
- **A kernel random number generator**: `csprng_fill()` in [`csprng.h`](../../include/kernel/csprng.h), which the TLS port is meant to use for its entropy instead of inventing its own.
- **SHA-256** and other hashes in [`sha256.h`](../../include/kernel/crypto/sha256.h) and its neighbours.

There is no HTTP code, no certificate store and no `wget` or `curl`.

**Planned design.** The plain-HTTP half comes first:

1. `url_parse()` splits a URL into scheme, host, port (80 or 443 by default), path and query without allocating, into storage the caller supplies. This step is built.
2. `http_get()` sends an HTTP/1.1 request over a TCP socket, parses the status line and headers, and follows up to five redirects.
3. `http_post()` adds request bodies and decodes chunked transfer encoding.
4. `wget <url> [-o file]` and `curl <url>` commands with a progress display.

Then the secure half:

5. The Mbed TLS kernel port: memory through `kmalloc`, randomness through the kernel generator, and a transport that sends over the kernel socket layer.
6. A certificate store loaded from `C:\Impossible\System\Certs\ca-bundle.crt`, planned as the Mozilla root bundle of about 130 authorities. That bundle is MPL-2.0 data, so adding it needs its own provenance and credits entries.
7. `https_get()` and `https_post()` with TLS 1.2 and 1.3 and full certificate chain and host name checks.
8. A keep-alive pool of up to eight connections per host, reused across requests and closed after 30 idle seconds.

```mermaid
flowchart LR
    CMD[wget / curl / apps] --> URL[url_parse]
    URL --> H[http_get / http_post]
    URL --> HS[https_get / https_post]
    HS --> TLS[Mbed TLS port]
    TLS --> CA[CA bundle]
    H --> POOL[keep-alive pool]
    TLS --> POOL
    POOL --> SOCK[socket layer, planned]
```

## What are its interfaces?

`url_parse()` and `url_is_https()` exist; the rest are planned.

| Interface | Purpose |
| --- | --- |
| `int url_parse(const char *input, char *buf, size_t buf_len, struct url *out)` | Split an HTTP or HTTPS URL into its parts, stored in the caller's `buf`; returns 0 or `-EINVAL` (built) |
| `url_is_https(&url)` | Whether a parsed URL is HTTPS (built) |
| `http_get(url, buf, max)`, `http_post(url, ct, body, blen, buf, max)` | Plain HTTP requests |
| `https_get()`, `https_post()` | The same over TLS |
| `wget`, `curl` | Command-line downloads |
| `C:\Impossible\System\Certs\ca-bundle.crt` | Trusted root certificates |

These are kernel functions first. User programs will reach HTTP through the socket system calls from [DNS Resolver and Sockets](dns-sockets.md), not through new system calls.

## How do I use it?

Only the URL parser can be used so far, from kernel code:

```c
#include "kernel/net/http.h"

char buf[64];
struct url url;
if (url_parse("https://example.com:8443/a?b=1", buf, sizeof(buf), &url) == 0) {
    /* url.scheme "https", url.host "example.com", url.port 8443,
     * url.path "/a", url.query "b=1", url_is_https(&url) is 1 */
}
```

The strings in `url` point into `buf`, so they stay valid only while the caller keeps `buf` unchanged (and, when parsing in place, the input string, which is then the same storage); copy anything that must outlive it. Every failure returns `-EINVAL`: a scheme other than HTTP or HTTPS, a malformed host, port, path, query or fragment, a path or query longer than 2,048 bytes, a buffer too small, or a `NULL` argument. On failure `url` is cleared (when it is not `NULL`) and `buf` is left untouched, so a caller never sees a partial result.

For the rest, the closest check today is confirming the library is vendored: the Mbed TLS row in `src/libs/PROVENANCE.md` names the exact upstream version and vendoring commit.

## What is not implemented yet?

- **Prerequisites**: TCP ([TCP and Network Infrastructure](tcp-network-infrastructure.md)) and name resolution and sockets ([DNS Resolver and Sockets](dns-sockets.md)).
- **Plain HTTP**: [HTTP GET](../../todo/07-networking/TODO-03-http-tls.md#2-http-get), [HTTP POST + Chunked Transfer Encoding](../../todo/07-networking/TODO-03-http-tls.md#3-http-post--chunked-transfer-encoding) and [`wget` / `curl` Shell Commands](../../todo/07-networking/TODO-03-http-tls.md#4-wget--curl-shell-commands).
- **TLS**: [Mbed TLS Kernel Port](../../todo/07-networking/TODO-03-http-tls.md#5-mbed-tls-kernel-port), [CA Certificate Store](../../todo/07-networking/TODO-03-http-tls.md#6-ca-certificate-store), [HTTPS GET / POST](../../todo/07-networking/TODO-03-http-tls.md#7-https-get--post) and [HTTP/1.1 Keep-Alive Connection Pool](../../todo/07-networking/TODO-03-http-tls.md#8-http11-keep-alive-connection-pool).
- **HTTP/2 and HTTP/3** are not planned.

## How does it compare with Windows 11 and Linux?

Windows 11 ships WinHTTP and WinINet, TLS in `schannel.dll`, the Windows Certificate Store and, since Windows 10, `curl.exe`. Linux distributions use libcurl and wget over OpenSSL or GnuTLS, with root certificates under `/etc/ssl/certs` and optional in-kernel TLS offload. Impossible OS plans a kernel-resident HTTP and TLS client on a mature vendored TLS library, so the browser, mail client and updater share one audited TLS path rather than each bringing its own.

## See also

- [HTTP and TLS roadmap](../../todo/07-networking/TODO-03-http-tls.md)
- [Kernel Libraries](../kernel/kernel-libraries.md)
- [DNS Resolver and Sockets](dns-sockets.md)
- [Web Browser](web-browser.md)
- [Networking](index.md)
