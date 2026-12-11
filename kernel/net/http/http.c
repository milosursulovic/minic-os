// Real hand-written HTTP/1.1 client + server - see http.h's own comment
// for scope. Client dispatches over kernel/net/tcp/tcp.h's tcp_stream_*
// or kernel/net/tls/tls.h's tls_* by URL scheme; server sits on the
// existing (previously unused) tcp_listen/tcp_accept/tcp_server_*
// (kernel/net/tcp/tcp.h).

#include "http.h"
#include "../tcp/tcp.h"
#include "../tls/ktls.h"
#include "../dns/dns.h"
#include "../../lib/strings.h"
#include "../../isr/isr.h"
#include "../../mm/heap/heap.h"
#include "../../../proc/lib/http/http.h"
#include "../../../proc/lib/http/url.h"

static bool append_str(char* out, int* p, int cap, const char* s) {
    int i = 0;
    while (s[i] != '\0') {
        if (*p >= cap) {
            return false;
        }
        out[*p] = s[i];
        *p = *p + 1;
        i = i + 1;
    }
    return true;
}

static bool append_decimal(char* out, int* p, int cap, uint64_t value) {
    uint8_t tmp[20];
    int len = format_decimal(value, tmp);
    int i = 0;
    while (i < len) {
        if (*p >= cap) {
            return false;
        }
        out[*p] = (char) tmp[i];
        *p = *p + 1;
        i = i + 1;
    }
    return true;
}

const http_header_t* http_find_header(const http_response_t* resp, const char* name) {
    for (int i = 0; i < resp->header_count; i++) {
        const http_header_t* h = &resp->headers[i];
        int n = 0;
        while (name[n] != '\0') {
            n++;
        }
        if ((int) h->name_len == n && streq_ci_n(h->name, name, n)) {
            return h;
        }
    }
    return NULL;
}

bool http_parse_response(uint8_t* raw, int raw_len, http_response_t* out) {
    out->status_code = 0;
    out->header_count = 0;
    out->body = NULL;
    out->body_len = 0;
    http_head* head = (http_head*) kalloc(sizeof(http_head));
    if (head == NULL || raw_len < 0) {
        kfree(head);
        return false;
    }
    bool ok = false;
    size_t pos = 0;
    for (;;) {
        size_t head_len = http_head_length(raw + pos, (size_t) raw_len - pos);
        if (head_len == 0 || !http_parse_head(raw + pos, head_len, head)) {
            goto done;
        }
        pos += head_len;
        if (head->status / 100 != 1 || head->status == 101) {
            break;  // interim 1xx responses come before the real one
        }
    }
    http_body body;
    if (http_body_init(&body, head, false) != HTTP_FRAMING_OK) {
        goto done;
    }
    size_t produced = 0;
    long used = http_body_feed(&body, raw + pos, (size_t) raw_len - pos, raw + pos, &produced);
    // Everything up to raw_len is all the server sent: a body that didn't
    // end by then was cut short.
    if (used < 0 || !http_body_finish(&body)) {
        goto done;
    }
    out->status_code = head->status;
    for (int i = 0; i < head->field_count && i < HTTP_MAX_HEADERS; i++) {
        out->headers[i] = head->fields[i];
    }
    out->header_count = head->field_count < HTTP_MAX_HEADERS ? head->field_count : HTTP_MAX_HEADERS;
    out->body = raw + pos;
    out->body_len = (int) produced;
    ok = true;
done:
    kfree(head);
    return ok;
}

// One receive call's room: the transports take a 16-bit length, and a
// bigger buffer (a 2 MB package download) used to wrap that to 0.
static uint16_t chunk_room(uint32_t room) {
    return (uint16_t) (room > 0xFFFFu ? 0xFFFFu : room);
}

bool http_fetch(const char* url, uint8_t* response_buf, uint32_t max_len, http_response_t* out) {
    return http_fetch_with_roots(url, response_buf, max_len, out, false);
}

// The URL and the request, off the 16KB kernel stack.
typedef struct {
    url_t url;
    char host[URL_HOST_MAX + 8];
    char request[URL_PATH_MAX + URL_HOST_MAX + 128];
} fetch_scratch;

bool http_fetch_with_roots(const char* url, uint8_t* response_buf, uint32_t max_len, http_response_t* out,
                           bool test_roots) {
    fetch_scratch* f = (fetch_scratch*) kalloc(sizeof(fetch_scratch));
    if (f == NULL) {
        return false;
    }
    bool ok = false;
    uint32_t addr;
    if (!url_parse(url, &f->url) || f->url.host_ipv6) {
        goto done;
    }
    uint8_t ip[4];
    if (url_parse_ipv4(f->url.host, &addr)) {
        ip[0] = (uint8_t) (addr >> 24);
        ip[1] = (uint8_t) (addr >> 16);
        ip[2] = (uint8_t) (addr >> 8);
        ip[3] = (uint8_t) addr;
    } else if (!dns_resolve_a(f->url.host, ip)) {
        goto done;
    }
    size_t request_len = 0;
    if (url_host_header(&f->url, f->host, sizeof(f->host)) > 0) {
        request_len = http_build_request(f->request, sizeof(f->request), "GET", f->url.path, f->host,
                                         "User-Agent: MiniC-OS\r\nConnection: close\r\n");
    }
    if (request_len == 0) {
        goto done;
    }

    uint32_t total_received = 0;
    bool sent;
    if (f->url.https) {
        int n = ktls_fetch(ip, f->url.port, f->url.host, (const uint8_t*) f->request, (uint32_t) request_len,
                           response_buf, max_len, test_roots);
        sent = n >= 0;
        total_received = n > 0 ? (uint32_t) n : 0;
    } else {
        tcp_conn_t conn;
        if (!tcp_stream_open(ip, f->url.port, &conn)) {
            goto done;
        }
        sent = tcp_stream_send(&conn, (const uint8_t*) f->request, (uint16_t) request_len);
        if (sent) {
            bool peer_open = true;
            while (peer_open && total_received < max_len) {
                uint16_t chunk_len;
                if (!tcp_stream_receive(&conn, &response_buf[total_received], chunk_room(max_len - total_received),
                                        3000, &chunk_len)) {
                    peer_open = false;
                } else {
                    total_received = total_received + chunk_len;
                }
            }
        }
        tcp_stream_close(&conn);
    }
    ok = sent && total_received > 0 && http_parse_response(response_buf, (int) total_received, out);
done:
    kfree(f);
    return ok;
}

// --- Server side ---

static int build_status_body(char* out, int cap) {
    int p = 0;
    bool ok = true;
    ok = ok && append_str(out, &p, cap, "minic-os HTTP server - uptime_ticks=");
    ok = ok && append_decimal(out, &p, cap, g_tick_count);
    ok = ok && append_str(out, &p, cap, "\n");
    if (!ok) {
        return 0;
    }
    return p;
}

bool http_serve_request(int conn_slot) {
    uint8_t buf[512];
    uint32_t total = 0;
    bool got_headers = false;
    while (total < sizeof(buf) - 1 && !got_headers) {
        uint32_t n = tcp_server_receive(conn_slot, &buf[total], (uint32_t) (sizeof(buf) - 1 - total), 3000);
        if (n == 0) {
            break;
        }
        total = total + n;
        if (find_bytes(buf, (int) total, "\r\n\r\n") >= 0) {
            got_headers = true;
        }
    }
    if (!got_headers) {
        tcp_server_close(conn_slot);
        return false;
    }

    int line_len = find_bytes(buf, (int) total, "\r\n");
    if (line_len < 0) {
        line_len = (int) total;
    }
    char path[256];
    path[0] = '\0';
    int sp1 = find_bytes(buf, line_len, " ");
    if (sp1 >= 0) {
        int path_start = sp1 + 1;
        int sp2 = find_bytes(&buf[path_start], line_len - path_start, " ");
        int path_len = (sp2 >= 0) ? sp2 : (line_len - path_start);
        if (path_len > 255) {
            path_len = 255;
        }
        int i = 0;
        while (i < path_len) {
            path[i] = (char) buf[path_start + i];
            i = i + 1;
        }
        path[path_len] = '\0';
    }

    int status_code;
    const char* status_text;
    char body[128];
    int body_len;
    if (streq(path, "/")) {
        status_code = 200;
        status_text = "OK";
        body_len = build_status_body(body, (int) sizeof(body));
    } else {
        status_code = 404;
        status_text = "Not Found";
        const char* msg = "Not Found\n";
        body_len = strlen_(msg);
        int i = 0;
        while (i < body_len) {
            body[i] = msg[i];
            i = i + 1;
        }
    }

    char response[512];
    int p = 0;
    bool ok = true;
    ok = ok && append_str(response, &p, (int) sizeof(response), "HTTP/1.1 ");
    ok = ok && append_decimal(response, &p, (int) sizeof(response), (uint64_t) status_code);
    ok = ok && append_str(response, &p, (int) sizeof(response), " ");
    ok = ok && append_str(response, &p, (int) sizeof(response), status_text);
    ok = ok && append_str(response, &p, (int) sizeof(response), "\r\nContent-Length: ");
    ok = ok && append_decimal(response, &p, (int) sizeof(response), (uint64_t) body_len);
    ok = ok && append_str(response, &p, (int) sizeof(response), "\r\nConnection: close\r\n\r\n");
    int i = 0;
    while (ok && i < body_len) {
        if (p >= (int) sizeof(response)) {
            ok = false;
        } else {
            response[p] = body[i];
            p = p + 1;
            i = i + 1;
        }
    }

    if (ok) {
        tcp_server_send(conn_slot, (const uint8_t*) response, (uint16_t) p);
    }
    tcp_server_close(conn_slot);
    return ok;
}
