// Kernel glue for proc/lib/tls - see ktls.h.

#include "ktls.h"
#include "../../../proc/lib/tls/tls.h"
#include "../tcp/tcp.h"
#include "../core/net_core.h"
#include "../../fs/vfs/vfs.h"
#include "../../drivers/rtc/rtc.h"
#include "../../security/random/random.h"
#include "../../sched/task.h"

#define ROOTS_PATH "/ext2/certs/roots.der"
#define TEST_ROOTS_PATH "/ext2/certs/test-roots.der"
#define ROOTS_MAX (256 * 1024)
#define TEST_ROOTS_MAX (16 * 1024)
#define FETCH_STACK (64 * 1024)
#define READ_TIMEOUT 3000

static uint8_t g_roots_der[ROOTS_MAX];
static uint8_t g_test_roots_der[TEST_ROOTS_MAX];
static cert_roots g_roots;       // the web roots
static cert_roots g_test_roots;  // the web roots + the test PKI's
static bool g_roots_loaded;
static bool g_test_roots_loaded;

static tls_conn g_conn;
static uint8_t g_stack[FETCH_STACK] __attribute__((aligned(16)));
static bool g_busy;
static char g_error[128];

typedef struct {
    const uint8_t* ip;
    uint16_t port;
    const char* host;
    const uint8_t* request;
    uint32_t request_len;
    uint8_t* out;
    uint32_t max;
    bool test_roots;
    int result;
    tcp_conn_t tcp;
} fetch_job;

static void set_error(const char* a, const char* b) {
    size_t n = 0;
    for (const char* p = a; *p && n + 1 < sizeof(g_error); p++) {
        g_error[n++] = *p;
    }
    for (const char* p = b; p && *p && n + 1 < sizeof(g_error); p++) {
        g_error[n++] = *p;
    }
    g_error[n] = 0;
}

const char* ktls_last_error(void) {
    return g_error;
}

static bool load_roots(bool test_roots) {
    if (!g_roots_loaded) {
        int n = vfs_read(ROOTS_PATH, g_roots_der, ROOTS_MAX, 0);
        cert_roots_init(&g_roots);
        if (n <= 0 || !cert_roots_add(&g_roots, g_roots_der, (size_t) n)) {
            set_error("cannot load ", ROOTS_PATH);
            return false;
        }
        cert_roots_init(&g_test_roots);
        cert_roots_add(&g_test_roots, g_roots_der, (size_t) n);
        g_roots_loaded = true;
    }
    if (test_roots && !g_test_roots_loaded) {
        int n = vfs_read(TEST_ROOTS_PATH, g_test_roots_der, TEST_ROOTS_MAX, 0);
        if (n <= 0 || !cert_roots_add(&g_test_roots, g_test_roots_der, (size_t) n)) {
            set_error("cannot load ", TEST_ROOTS_PATH);
            return false;
        }
        g_test_roots_loaded = true;
    }
    return true;
}

// Days from 1970-01-01 (proleptic Gregorian).
static int64_t days_from_civil(int64_t y, int64_t m, int64_t d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

static int64_t unix_now(void) {
    uint8_t day, month, hour, minute, second;
    uint16_t year;
    rtc_read_date(&day, &month, &year);
    rtc_read_time(&hour, &minute, &second);
    return days_from_civil(year, month, day) * 86400 + hour * 3600 + minute * 60 + second;
}

static int io_send(void* ctx, const uint8_t* data, size_t len) {
    uint16_t n = len > 0xFFFF ? 0xFFFF : (uint16_t) len;
    return tcp_stream_send((tcp_conn_t*) ctx, data, n) ? n : -1;
}

static int io_recv(void* ctx, uint8_t* buf, size_t len) {
    tcp_conn_t* tcp = (tcp_conn_t*) ctx;
    uint16_t n = 0;
    if (tcp_stream_receive(tcp, buf, len > 0xFFFF ? 0xFFFF : (uint16_t) len, READ_TIMEOUT, &n)) {
        return n;
    }
    return tcp->peer_finished ? 0 : -1;
}

static bool io_random(uint8_t* buf, size_t len) {
    random_bytes(buf, len);
    return true;
}

// Runs on g_stack.
static void fetch_on_stack(void* arg) {
    fetch_job* job = (fetch_job*) arg;
    job->result = -1;
    if (!load_roots(job->test_roots)) {
        return;
    }
    if (!tcp_stream_open((uint8_t*) job->ip, job->port, &job->tcp)) {
        set_error("cannot connect", NULL);
        return;
    }
    tls_config cfg;
    cfg.send = io_send;
    cfg.recv = io_recv;
    cfg.io_ctx = &job->tcp;
    cfg.random = io_random;
    cfg.roots = job->test_roots ? &g_test_roots : &g_roots;
    cfg.host = job->host;
    cfg.now = unix_now();
    cfg.max_version = TLS_VERSION_13;
    if (!tls_connect(&g_conn, &cfg)) {
        if (g_conn.error == TLS_ERR_CERTIFICATE) {
            set_error("certificate rejected: ", cert_error_string(g_conn.cert_error));
        } else {
            set_error("handshake failed: ", tls_error_string(g_conn.error));
        }
        tcp_stream_close(&job->tcp);
        return;
    }
    if (tls_write(&g_conn, job->request, job->request_len) < 0) {
        set_error("send failed: ", tls_error_string(g_conn.error));
    } else {
        uint32_t total = 0;
        while (total < job->max) {
            int n = tls_read(&g_conn, job->out + total, job->max - total);
            if (n <= 0) {
                if (n < 0 && total == 0) {
                    set_error("read failed: ", tls_error_string(g_conn.error));
                }
                break;
            }
            total += (uint32_t) n;
        }
        job->result = total > 0 ? (int) total : -1;
        if (total > 0) {
            set_error("ok", NULL);
        }
    }
    tls_close(&g_conn);
    tcp_stream_close(&job->tcp);
}

// Calls fn(arg) with rsp at `top`, then comes back to this stack.
static void call_on_stack(void (*fn)(void*), void* arg, uint8_t* top) {
    __asm__ volatile(
        "mov %%rsp, %%rbx\n\t"
        "mov %[top], %%rsp\n\t"
        "call *%[fn]\n\t"
        "mov %%rbx, %%rsp\n\t"
        : "+D"(arg)
        : [fn] "r"(fn), [top] "r"(top)
        : "rbx", "rax", "rcx", "rdx", "rsi", "r8", "r9", "r10", "r11", "memory", "cc");
}

int ktls_fetch(const uint8_t* ip, uint16_t port, const char* host, const uint8_t* request, uint32_t request_len,
               uint8_t* out, uint32_t max, bool test_roots) {
    for (;;) {
        uint64_t flags = net_lock();
        if (!g_busy) {
            g_busy = true;
            net_unlock(flags);
            break;
        }
        net_unlock(flags);
        yield();
    }
    fetch_job job;
    job.ip = ip;
    job.port = port;
    job.host = host;
    job.request = request;
    job.request_len = request_len;
    job.out = out;
    job.max = max;
    job.test_roots = test_roots;
    job.result = -1;
    call_on_stack(fetch_on_stack, &job, g_stack + FETCH_STACK);
    g_busy = false;
    return job.result;
}
