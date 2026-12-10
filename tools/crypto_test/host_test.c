// Host harness for proc/lib/crypto/: runs vector files produced by
// tools/crypto_test/vectors.py through the same runner the ring3
// `cryptotest` program uses. `make cryptotest-host` builds and runs it on
// build/vectors/all.txt. Exit status 1 on any failure.

#include <stdio.h>
#include <stdlib.h>
#include "../../proc/demo/crypto_test/runner.h"

static int g_shown;

static void show_failure(uint32_t line, const char* text, size_t len) {
    if (g_shown++ < 20) {
        printf("FAIL line %u: %.*s\n", line, (int) (len > 160 ? 160 : len), text);
    }
}

int main(int argc, char** argv) {
    int bad = 0;
    for (int i = 1; i < argc; i++) {
        FILE* f = fopen(argv[i], "rb");
        if (!f) {
            perror(argv[i]);
            return 2;
        }
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        char* text = malloc((size_t) size + 1);
        if (!text || fread(text, 1, (size_t) size, f) != (size_t) size) {
            fprintf(stderr, "%s: read failed\n", argv[i]);
            return 2;
        }
        fclose(f);
        runner_result r;
        run_vectors(text, (size_t) size, &r, show_failure);
        printf("%s: passed=%u failed=%u acceptable=%u malformed=%u\n", argv[i], r.passed, r.failed, r.acceptable,
               r.malformed);
        bad |= r.failed != 0 || r.malformed != 0;
        free(text);
    }
    return bad;
}
