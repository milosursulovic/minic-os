// Host interop harness for proc/lib/tls/: connects with BSD sockets,
// runs the handshake, sends a GET and prints what was negotiated plus the
// HTTP status line.
//
//   tls_client [-r roots.der]... [-2] [-n name] [-p path] [-t unixtime] host port
//
// -r adds a root file (several allowed), -2 stops at TLS 1.2, -n is the
// name used for SNI and the certificate check (default: host), -t fixes
// the clock. Exit status 0 when the handshake and GET succeed; otherwise
// the last line is "error: <reason>".

#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "../../proc/lib/tls/tls.h"

static int io_send(void* ctx, const uint8_t* data, size_t len) {
    return (int) send(*(int*) ctx, data, len, MSG_NOSIGNAL);
}

static int io_recv(void* ctx, uint8_t* buf, size_t len) {
    ssize_t n = recv(*(int*) ctx, buf, len, 0);
    return n < 0 ? -1 : (int) n;
}

static bool host_random(uint8_t* buf, size_t len) {
    return getrandom(buf, len, 0) == (ssize_t) len;
}

static uint8_t* read_file(const char* path, size_t* len) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    *len = (size_t) ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* buf = malloc(*len);
    if (fread(buf, 1, *len, f) != *len) {
        exit(2);
    }
    fclose(f);
    return buf;
}

static const char* group_name(uint16_t g) {
    return g == 0x1d ? "x25519" : g == 0x17 ? "P-256" : g == 0x18 ? "P-384" : "?";
}

int main(int argc, char** argv) {
    static cert_roots roots;
    static tls_conn conn;
    cert_roots_init(&roots);
    const char* name = NULL;
    const char* path = "/";
    uint16_t max_version = TLS_VERSION_13;
    int64_t now = (int64_t) time(NULL);
    int opt;
    while ((opt = getopt(argc, argv, "r:2n:p:t:")) != -1) {
        if (opt == 'r') {
            size_t len;
            uint8_t* der = read_file(optarg, &len);
            if (!cert_roots_add(&roots, der, len)) {
                fprintf(stderr, "bad roots file %s\n", optarg);
                return 2;
            }
        } else if (opt == '2') {
            max_version = TLS_VERSION_12;
        } else if (opt == 'n') {
            name = optarg;
        } else if (opt == 'p') {
            path = optarg;
        } else if (opt == 't') {
            now = strtoll(optarg, NULL, 10);
        } else {
            return 2;
        }
    }
    if (optind + 2 != argc) {
        fprintf(stderr, "usage: tls_client [-r roots.der]... [-2] [-n name] [-p path] [-t time] host port\n");
        return 2;
    }
    const char* host = argv[optind];
    if (!name) {
        name = host;
    }

    struct addrinfo hints = {0}, *ai;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, argv[optind + 1], &hints, &ai) != 0) {
        printf("error: cannot resolve %s\n", host);
        return 1;
    }
    int fd = socket(ai->ai_family, SOCK_STREAM, 0);
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
        printf("error: cannot connect\n");
        return 1;
    }
    freeaddrinfo(ai);

    tls_config cfg = {io_send, io_recv, &fd, host_random, &roots, name, now, max_version};
    if (!tls_connect(&conn, &cfg)) {
        if (conn.error == TLS_ERR_CERTIFICATE) {
            printf("error: %s: %s\n", tls_error_string(conn.error), cert_error_string(conn.cert_error));
        } else if (conn.error == TLS_ERR_ALERT) {
            printf("error: %s: %d\n", tls_error_string(conn.error), conn.alert_code);
        } else {
            printf("error: %s\n", tls_error_string(conn.error));
        }
        return 1;
    }
    printf("version: TLS 1.%d\n", conn.version == TLS_VERSION_13 ? 3 : 2);
    printf("suite: %s\n", tls_suite_name(conn.suite));
    printf("group: %s\n", group_name(conn.group));
    printf("signature: 0x%04x\n", conn.sig_scheme);
    printf("alpn: %s\n", conn.alpn_http11 ? "http/1.1" : "none");

    char req[512];
    int n = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\nUser-Agent: minic-os-tls-test\r\n\r\n",
                     path, name);
    if (tls_write(&conn, (const uint8_t*) req, (size_t) n) != n) {
        printf("error: write: %s\n", tls_error_string(conn.error));
        return 1;
    }
    static uint8_t buf[65536];
    size_t total = 0;
    char status[128] = "";
    for (;;) {
        int got = tls_read(&conn, buf, sizeof(buf));
        if (got < 0) {
            printf("error: read: %s\n", tls_error_string(conn.error));
            return 1;
        }
        if (got == 0) {
            break;
        }
        if (total == 0) {
            size_t i = 0;
            while (i < (size_t) got && i < sizeof(status) - 1 && buf[i] != '\r' && buf[i] != '\n') {
                status[i] = (char) buf[i];
                i++;
            }
            status[i] = 0;
        }
        total += (size_t) got;
    }
    tls_close(&conn);
    close(fd);
    printf("response: %s (%zu bytes)\n", status, total);
    return status[0] ? 0 : 1;
}
