// Host harness for the image decoders in proc/lib (built under ASan/UBSan
// by `make imagetest-host`).
//
//   image_host_test compare <image> <ref.png> [frame]   decode (a GIF: up to
//       that frame, composited), apply the EXIF
//       orientation (as Chrome does), compare with a reference PNG (made by
//       tools/image_test/compare.py from Chrome's own decode); prints
//       "<w>x<h> maxdiff=<n> diff=<pixels> psnr=<dB>" or "fail"
//   image_host_test hash <image>                 "<w>x<h> <sha256>" of the decoded
//       RGBA bytes (orientation applied) - the form of the big references
//   image_host_test info <image>                 parse only
//   image_host_test crash <image>...             decode each, nothing compared:
//       the sanitizers are the check (prints ok/fail per file)

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel/security/hash/sha256.h"
#include "proc/lib/image/image.h"

#define MAX_SCRATCH (1ull << 30)
#define MAX_PIXELS (1ull << 26)  // what a caller would accept (the tallest reference is ~31k x 1k)

typedef struct {
    uint32_t w, h;
    uint32_t* px;  // 0xAARRGGBB
} image;

static uint8_t* read_file(const char* path, uint32_t* size) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* d = malloc(n ? (size_t)n : 1);
    if (n && fread(d, 1, (size_t)n, f) != (size_t)n) n = 0;
    fclose(f);
    *size = (uint32_t)n;
    return d;
}

// References are stored upright: decoded without orientation.
static bool decode_png(const uint8_t* d, uint32_t n, image* out) {
    png_info info;
    if (!png_parse(d, n, &info)) return false;
    uint8_t* scratch = malloc(png_scratch_size(&info));
    out->w = info.width;
    out->h = info.height;
    out->px = malloc((size_t)info.width * info.height * 4);
    bool ok = png_decode_into(d, n, &info, scratch, out->px);
    free(scratch);
    return ok;
}

// The first frame (what createImageBitmap gives), or frame <frame>.
static bool decode_gif(const uint8_t* d, uint32_t n, image* out, uint32_t frame) {
    gif_info info;
    if (!gif_parse(d, n, &info)) return false;
    uint8_t* scratch = malloc(gif_scratch_size(&info));
    out->w = info.width;
    out->h = info.height;
    out->px = malloc((size_t)info.width * info.height * 4);
    gif_cursor cur;
    gif_rewind(&info, &cur, out->px);
    bool ok = true;
    for (uint32_t i = 0; i <= frame && ok; i++) ok = gif_next_frame(d, n, &info, &cur, scratch, out->px);
    free(scratch);
    return ok;
}

// Frame 0 goes through proc/lib/image (sniffing, orientation), as the
// browser decodes; later GIF frames through gif.h directly.
static bool decode_any_frame(const uint8_t* d, uint32_t n, image* out, uint32_t frame) {
    out->px = 0;
    if (frame) return image_sniff(d, n) == IMAGE_GIF && decode_gif(d, n, out, frame);
    image_info info;
    if (!image_parse(d, n, &info)) return false;
    uint64_t need = image_scratch_size(&info);
    if (need > MAX_SCRATCH || image_pixels(&info) > MAX_PIXELS) return false;
    uint8_t* scratch = malloc(need ? need : 1);
    out->w = info.width;
    out->h = info.height;
    out->px = malloc(image_pixels(&info) * 4);
    bool ok = image_decode(d, n, &info, scratch, out->px);
    free(scratch);
    return ok;
}

static bool decode_any(const uint8_t* d, uint32_t n, image* out) { return decode_any_frame(d, n, out, 0); }

static int cmd_compare(const char* path, const char* ref_path, uint32_t frame) {
    uint32_t n, rn;
    uint8_t* d = read_file(path, &n);
    uint8_t* r = read_file(ref_path, &rn);
    if (!d || !r) {
        printf("missing file\n");
        return 1;
    }
    image a, b;
    bool ok = decode_any_frame(d, n, &a, frame);
    if (!decode_png(r, rn, &b)) {
        printf("bad reference\n");
        free(a.px);
        free(b.px);
        free(d);
        free(r);
        return 1;
    }
    if (!ok) {
        printf("fail\n");
        free(a.px);
        free(b.px);
        free(d);
        free(r);
        return 0;
    }
    if (a.w != b.w || a.h != b.h) {
        printf("%ux%u size-mismatch ref=%ux%u\n", a.w, a.h, b.w, b.h);
        free(a.px);
        free(b.px);
        free(d);
        free(r);
        return 0;
    }
    uint32_t maxdiff = 0;
    uint64_t diff = 0;
    double sq = 0;
    uint64_t samples = 0;
    for (size_t i = 0; i < (size_t)a.w * a.h; i++) {
        uint32_t p = a.px[i], q = b.px[i];
        uint32_t pa = p >> 24, qa = q >> 24;
        bool differs = pa != qa;
        int32_t da = (int32_t)pa - (int32_t)qa;
        sq += (double)da * da;
        samples++;
        if ((uint32_t)abs(da) > maxdiff) maxdiff = (uint32_t)abs(da);
        if (qa && pa) {  // color is meaningless only where both are fully transparent
            for (int s = 0; s < 24; s += 8) {
                int32_t dv = (int32_t)((p >> s) & 255) - (int32_t)((q >> s) & 255);
                if (dv) differs = true;
                if ((uint32_t)abs(dv) > maxdiff) maxdiff = (uint32_t)abs(dv);
                sq += (double)dv * dv;
                samples++;
            }
        }
        if (differs) diff++;
    }
    double mse = sq / (double)(samples ? samples : 1);
    if (mse == 0) printf("%ux%u maxdiff=0 diff=0 psnr=inf\n", a.w, a.h);
    else printf("%ux%u maxdiff=%u diff=%llu psnr=%.2f\n", a.w, a.h, maxdiff, (unsigned long long)diff, 10 * log10(255.0 * 255.0 / mse));
    free(a.px);
    free(b.px);
    free(d);
    free(r);
    return 0;
}

static void print_hash(const image* img) {
    sha256_ctx ctx;
    sha256_init(&ctx);
    for (size_t i = 0; i < (size_t)img->w * img->h; i++) {
        uint32_t p = img->px[i];
        uint8_t rgba[4] = {(uint8_t)(p >> 16), (uint8_t)(p >> 8), (uint8_t)p, (uint8_t)(p >> 24)};
        sha256_update(&ctx, rgba, 4);
    }
    uint8_t digest[32];
    sha256_final(&ctx, digest);
    printf("%ux%u ", img->w, img->h);
    for (int i = 0; i < 32; i++) printf("%02x", digest[i]);
    printf("\n");
}

static int cmd_hash(const char* path) {
    uint32_t n;
    uint8_t* d = read_file(path, &n);
    image img;
    if (!d || !decode_any(d, n, &img)) printf("fail\n");
    else print_hash(&img);
    if (d) free(img.px);
    free(d);
    return 0;
}

static int cmd_info(const char* path) {
    uint32_t n;
    uint8_t* d = read_file(path, &n);
    if (!d) return 1;
    jpeg_info info;
    if (n >= 2 && d[0] == 0xFF && jpeg_parse(d, n, &info)) {
        printf("jpeg %ux%u comps=%u progressive=%d color=%u orientation=%u hmax=%u vmax=%u scratch=%llu\n", info.width,
               info.height, info.components, info.progressive, info.color, info.orientation, info.hmax, info.vmax,
               (unsigned long long)info.scratch_size);
        for (uint32_t i = 0; i < info.components; i++)
            printf("  comp %u id=%u h=%u v=%u tq=%u\n", i, info.comp[i].id, info.comp[i].h, info.comp[i].v, info.comp[i].tq);
    } else {
        printf("unrecognized\n");
    }
    free(d);
    return 0;
}

static int cmd_crash(int argc, char** argv) {
    for (int i = 0; i < argc; i++) {
        uint32_t n;
        uint8_t* d = read_file(argv[i], &n);
        if (!d) continue;
        image img;
        bool ok = decode_any(d, n, &img);
        printf("%s %s\n", ok ? "ok" : "fail", argv[i]);
        free(img.px);
        free(d);
    }
    return 0;
}

// Prints a column of pixels (every <step> rows at x) - for looking at
// where two decodes part ways.
static int cmd_column(const char* path, uint32_t x, uint32_t step) {
    uint32_t n;
    uint8_t* d = read_file(path, &n);
    image img;
    if (!d || !decode_any(d, n, &img)) {
        printf("fail\n");
        return 0;
    }
    for (uint32_t y = 0; y < img.h && x < img.w; y += step) printf("%u: %08x\n", y, img.px[(size_t)y * img.w + x]);
    free(img.px);
    free(d);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 5 && !strcmp(argv[1], "column")) return cmd_column(argv[2], (uint32_t)atoi(argv[3]), (uint32_t)atoi(argv[4]));
    if (argc >= 4 && !strcmp(argv[1], "compare")) return cmd_compare(argv[2], argv[3], argc >= 5 ? (uint32_t)atoi(argv[4]) : 0);
    if (argc >= 3 && !strcmp(argv[1], "info")) return cmd_info(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "hash")) return cmd_hash(argv[2]);
    if (argc >= 2 && !strcmp(argv[1], "crash")) return cmd_crash(argc - 2, argv + 2);
    fprintf(stderr, "usage: image_host_test compare <image> <ref.png> | hash <image> | info <image> | crash <image>...\n");
    return 2;
}
