#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// The browser's network side: one page load - DNS, TCP (IPv4 or IPv6),
// TLS for https://, an HTTP/1.1 GET, redirects, chunked and Content-Length
// framing, gzip/deflate content coding. Runs on the browser's network
// thread; the UI thread only reads a result once the load has finished.

#define LOAD_URL_MAX 2400
#define LOAD_BODY_MAX (64u << 20)   // a bigger response is refused
#define LOAD_MAX_REDIRECTS 20

typedef enum {
    LOAD_OK,
    LOAD_ERR_URL,        // not an http:// or https:// URL we can parse
    LOAD_ERR_DNS,        // the name didn't resolve
    LOAD_ERR_CONNECT,    // refused or unreachable
    LOAD_ERR_TIMEOUT,    // the server went quiet
    LOAD_ERR_TLS,        // the TLS handshake or a record failed
    LOAD_ERR_CERT,       // the certificate chain or name didn't check out
    LOAD_ERR_PROTOCOL,   // a malformed HTTP response
    LOAD_ERR_TRUNCATED,  // the connection closed before the response ended
    LOAD_ERR_TOO_LARGE,  // past LOAD_BODY_MAX (or its header block past HTTP_HEAD_MAX)
    LOAD_ERR_REDIRECTS,  // more than LOAD_MAX_REDIRECTS
    LOAD_ERR_ENCODING,   // an unknown or corrupt content coding
    LOAD_ERR_STOPPED,    // the user pressed Stop
    LOAD_ERR_MEMORY,     // out of memory
    LOAD_ERR_ROOTS,      // the root certificate store couldn't be loaded
} load_error;

typedef struct {
    uint8_t* p;
    size_t len;
    size_t cap;  // mapped bytes (gt_mem_map); 0 = nothing mapped
} load_buffer;

typedef struct {
    load_error error;
    char detail[192];        // why, in words (an error page shows it)
    char url[LOAD_URL_MAX];  // where the load ended, after redirects
    int status;              // the final response's status code
    int redirects;
    load_buffer head;        // the final response's header block, byte for byte
    load_buffer body;        // its body with transfer and content coding undone
    size_t wire_body_len;    // the body as sent (still content-coded)
    bool https;
    uint16_t tls_version;
    uint16_t tls_suite;
    uint64_t ticks;          // the whole load
    uint64_t ticks_connect;  // of that: name lookup + TCP connect (all hops)
    uint64_t ticks_tls;      // TLS handshakes
    uint64_t ticks_wait;     // request sent -> first response byte
} load_result;

// Loads url into *out (which must start zeroed or freed). cancel is
// polled while waiting on the network; setting it ends the load with
// LOAD_ERR_STOPPED.
void loader_run(const char* url, load_result* out, volatile bool* cancel);
void load_result_free(load_result* r);

// Also trust the test PKI's roots (/ext2/certs/test-roots.der) - only a
// test turns this on, never the default store.
void loader_use_test_roots(void);

// Body bytes received so far by the running load (progress display).
uint64_t loader_progress(void);

// Seconds since the epoch (UTC) from the RTC; false if it can't be read.
bool loader_unix_now(int64_t* now);

// A stable short name for each error ("dns", "cert", ...).
const char* load_error_name(load_error e);

#pragma GCC visibility pop
