// The system icon set - see icons.h.

#include "icons.h"
#include "../png/png.h"

#pragma GCC visibility push(hidden)
extern uint8_t g_icon_terminal_start;
extern uint8_t g_icon_terminal_end;
extern uint8_t g_icon_files_start;
extern uint8_t g_icon_files_end;
extern uint8_t g_icon_settings_start;
extern uint8_t g_icon_settings_end;
extern uint8_t g_icon_devices_start;
extern uint8_t g_icon_devices_end;
extern uint8_t g_icon_services_start;
extern uint8_t g_icon_services_end;
extern uint8_t g_icon_wifi_start;
extern uint8_t g_icon_wifi_end;
extern uint8_t g_icon_editor_start;
extern uint8_t g_icon_editor_end;
extern uint8_t g_icon_calculator_start;
extern uint8_t g_icon_calculator_end;
extern uint8_t g_icon_taskmgr_start;
extern uint8_t g_icon_taskmgr_end;
extern uint8_t g_icon_sysmon_start;
extern uint8_t g_icon_sysmon_end;
extern uint8_t g_icon_folder_start;
extern uint8_t g_icon_folder_end;
extern uint8_t g_icon_file_start;
extern uint8_t g_icon_file_end;
extern uint8_t g_icon_image_start;
extern uint8_t g_icon_image_end;
extern uint8_t g_icon_app_start;
extern uint8_t g_icon_app_end;
extern uint8_t g_icon_power_start;
extern uint8_t g_icon_power_end;
extern uint8_t g_icon_logo_start;
extern uint8_t g_icon_logo_end;
extern uint8_t g_icon_user_start;
extern uint8_t g_icon_user_end;
extern uint8_t g_icon_network_start;
extern uint8_t g_icon_network_end;
extern uint8_t g_icon_archive_start;
extern uint8_t g_icon_archive_end;
extern uint8_t g_icon_software_start;
extern uint8_t g_icon_software_end;
extern uint8_t g_icon_player_start;
extern uint8_t g_icon_player_end;
extern uint8_t g_icon_audio_start;
extern uint8_t g_icon_audio_end;
extern uint8_t g_icon_browser_start;
extern uint8_t g_icon_browser_end;
#pragma GCC visibility pop

static image g_icons[ICON_COUNT];
static bool g_icon_decoded[ICON_COUNT];

// The blob bounds of icon `id`. A switch, not a static table of
// pointers: a table would need 64-bit absolute relocations, which the
// ELF32 container this kernel links into can't represent.
static bool icon_blob(int id, const uint8_t** start, const uint8_t** end) {
    switch (id) {
        case 0:
            *start = &g_icon_terminal_start;
            *end = &g_icon_terminal_end;
            return true;
        case 1:
            *start = &g_icon_files_start;
            *end = &g_icon_files_end;
            return true;
        case 2:
            *start = &g_icon_settings_start;
            *end = &g_icon_settings_end;
            return true;
        case 3:
            *start = &g_icon_devices_start;
            *end = &g_icon_devices_end;
            return true;
        case 4:
            *start = &g_icon_services_start;
            *end = &g_icon_services_end;
            return true;
        case 5:
            *start = &g_icon_wifi_start;
            *end = &g_icon_wifi_end;
            return true;
        case 6:
            *start = &g_icon_editor_start;
            *end = &g_icon_editor_end;
            return true;
        case 7:
            *start = &g_icon_calculator_start;
            *end = &g_icon_calculator_end;
            return true;
        case 8:
            *start = &g_icon_taskmgr_start;
            *end = &g_icon_taskmgr_end;
            return true;
        case 9:
            *start = &g_icon_sysmon_start;
            *end = &g_icon_sysmon_end;
            return true;
        case 10:
            *start = &g_icon_folder_start;
            *end = &g_icon_folder_end;
            return true;
        case 11:
            *start = &g_icon_file_start;
            *end = &g_icon_file_end;
            return true;
        case 12:
            *start = &g_icon_image_start;
            *end = &g_icon_image_end;
            return true;
        case 13:
            *start = &g_icon_app_start;
            *end = &g_icon_app_end;
            return true;
        case 14:
            *start = &g_icon_power_start;
            *end = &g_icon_power_end;
            return true;
        case 15:
            *start = &g_icon_logo_start;
            *end = &g_icon_logo_end;
            return true;
        case 16:
            *start = &g_icon_user_start;
            *end = &g_icon_user_end;
            return true;
        case 17:
            *start = &g_icon_network_start;
            *end = &g_icon_network_end;
            return true;
        case 18:
            *start = &g_icon_archive_start;
            *end = &g_icon_archive_end;
            return true;
        case 19:
            *start = &g_icon_software_start;
            *end = &g_icon_software_end;
            return true;
        case 20:
            *start = &g_icon_player_start;
            *end = &g_icon_player_end;
            return true;
        case 21:
            *start = &g_icon_audio_start;
            *end = &g_icon_audio_end;
            return true;
        case 22:
            *start = &g_icon_browser_start;
            *end = &g_icon_browser_end;
            return true;
        default:
            return false;
    }
}

static const image* icon_image(int id) {
    if (id < 0 || id >= ICON_COUNT) {
        return 0;
    }
    if (!g_icon_decoded[id]) {
        const uint8_t* start;
        const uint8_t* end;
        if (!icon_blob(id, &start, &end) || !png_decode_argb(start, (uint32_t) (end - start), &g_icons[id])) {
            return 0;
        }
        g_icon_decoded[id] = true;
    }
    return &g_icons[id];
}

// Area-average resampling: each output pixel is the coverage-weighted
// mean of the source pixels under it (exact box filter, 16.16 fixed
// point), colors weighted by alpha so transparent pixels don't darken
// the edges.
bool icon_get(int id, uint32_t size, uint32_t* out) {
    const image* img = icon_image(id);
    return img != 0 && size <= ICON_SOURCE_SIZE && icon_scale(img, size, out);
}

bool icon_scale(const image* img, uint32_t size, uint32_t* out) {
    if (size == 0 || img->width == 0 || img->width != img->height) {
        return false;
    }
    uint32_t src = img->width;
    for (uint32_t oy = 0; oy < size; oy++) {
        uint64_t y0 = (uint64_t) oy * src * 65536 / size;
        uint64_t y1 = (uint64_t) (oy + 1) * src * 65536 / size;
        for (uint32_t ox = 0; ox < size; ox++) {
            uint64_t x0 = (uint64_t) ox * src * 65536 / size;
            uint64_t x1 = (uint64_t) (ox + 1) * src * 65536 / size;
            uint64_t sum_a = 0;
            uint64_t sum_r = 0;
            uint64_t sum_g = 0;
            uint64_t sum_b = 0;
            uint64_t area = 0;
            for (uint64_t sy = y0 >> 16; sy < src && (sy << 16) < y1; sy++) {
                uint64_t top = (sy << 16) > y0 ? (sy << 16) : y0;
                uint64_t bottom = ((sy + 1) << 16) < y1 ? ((sy + 1) << 16) : y1;
                uint64_t wy = bottom - top;
                for (uint64_t sx = x0 >> 16; sx < src && (sx << 16) < x1; sx++) {
                    uint64_t left = (sx << 16) > x0 ? (sx << 16) : x0;
                    uint64_t right = ((sx + 1) << 16) < x1 ? ((sx + 1) << 16) : x1;
                    uint64_t w = (wy * (right - left)) >> 16;
                    uint32_t p = img->pixels[sy * src + sx];
                    uint64_t a = p >> 24;
                    sum_a += a * w;
                    sum_r += ((p >> 16) & 0xFF) * a * w;
                    sum_g += ((p >> 8) & 0xFF) * a * w;
                    sum_b += (p & 0xFF) * a * w;
                    area += w;
                }
            }
            uint32_t pixel = 0;
            if (sum_a != 0 && area != 0) {
                uint32_t a = (uint32_t) (sum_a / area);
                uint32_t r = (uint32_t) (sum_r / sum_a);
                uint32_t g = (uint32_t) (sum_g / sum_a);
                uint32_t b = (uint32_t) (sum_b / sum_a);
                pixel = (a << 24) | (r << 16) | (g << 8) | b;
            }
            out[oy * size + ox] = pixel;
        }
    }
    return true;
}
