// Intel High Definition Audio controller + codec - see hda.h. Register
// offsets, verbs and parameter ids are the HDA specification's own
// constants.

#include "hda.h"
#include "../io/io.h"
#include "../pci/pci.h"
#include "../device_manager/device_manager.h"
#include "../../mm/paging/paging.h"
#include "../../mm/frames/frames.h"
#include "../../lib/strings.h"

static const uint64_t HDA_MMIO_VADDR = 0x6B000000;
#define HDA_MMIO_PAGES 4

// Controller registers.
#define REG_GCAP 0x00
#define REG_GCTL 0x08
#define REG_STATESTS 0x0E
#define REG_INTCTL 0x20
#define REG_CORBLBASE 0x40
#define REG_CORBUBASE 0x44
#define REG_CORBWP 0x48
#define REG_CORBRP 0x4A
#define REG_CORBCTL 0x4C
#define REG_CORBSIZE 0x4E
#define REG_RIRBLBASE 0x50
#define REG_RIRBUBASE 0x54
#define REG_RIRBWP 0x58
#define REG_RINTCNT 0x5A
#define REG_RIRBCTL 0x5C
#define REG_RIRBSTS 0x5D
#define REG_RIRBSIZE 0x5E
#define REG_DPLBASE 0x70
#define REG_DPUBASE 0x74
#define REG_SD_BASE 0x80
#define SD_SIZE 0x20
// Stream descriptor registers (offsets inside one).
#define SD_CTL 0x00
#define SD_STS 0x03
#define SD_LPIB 0x04
#define SD_CBL 0x08
#define SD_LVI 0x0C
#define SD_FMT 0x12
#define SD_BDPL 0x18
#define SD_BDPU 0x1C

#define CORB_ENTRIES 256
#define RIRB_ENTRIES 256
#define BDL_ENTRIES 4

// Codec verbs and parameters.
#define VERB_GET_PARAM 0xF00
#define VERB_GET_CONN_LIST 0xF02
#define VERB_GET_CONFIG_DEFAULT 0xF1C
#define VERB_SET_CONN_SELECT 0x701
#define VERB_SET_POWER 0x705
#define VERB_SET_STREAM 0x706
#define VERB_SET_PIN_CTL 0x707
#define VERB_SET_EAPD 0x70C
#define VERB4_SET_FORMAT 0x2
#define VERB4_SET_AMP 0x3
#define PARAM_VENDOR_ID 0x00
#define PARAM_NODE_COUNT 0x04
#define PARAM_FG_TYPE 0x05
#define PARAM_WIDGET_CAPS 0x09
#define PARAM_PIN_CAPS 0x0C
#define PARAM_IN_AMP_CAPS 0x0D
#define PARAM_CONN_LEN 0x0E
#define PARAM_OUT_AMP_CAPS 0x12

#define WIDGET_OUTPUT 0x0
#define WIDGET_INPUT 0x1
#define WIDGET_MIXER 0x2
#define WIDGET_SELECTOR 0x3
#define WIDGET_PIN 0x4

// 48 kHz, 16 bits, 2 channels (base 48k, x1, /1; bits 001; channels - 1).
#define STREAM_FORMAT 0x0011
#define OUT_STREAM_TAG 1
#define IN_STREAM_TAG 2

#define MAX_NODES 96
#define MAX_CONN 16
#define PATH_MAX 8

typedef struct {
    uint8_t type;
    uint32_t caps;
    uint32_t pin_caps;
    uint32_t config;
    uint8_t conn_count;
    uint8_t conn[MAX_CONN];
} widget;

typedef struct __attribute__((packed)) {
    uint64_t address;
    uint32_t length;
    uint32_t flags;
} bdl_entry;

static volatile uint8_t* g_mmio;
static bool g_present;
static uint32_t* g_corb;
static uint64_t* g_rirb;
static uint16_t g_rirb_read;
static uint8_t g_codec;
static uint32_t g_codec_id;
static uint8_t g_afg;
static uint8_t g_first_node;
static uint8_t g_node_count;
static widget g_widgets[MAX_NODES];

static uint32_t g_out_sd;  // stream descriptor register offsets
static uint32_t g_in_sd;
static int16_t* g_out_ring;
static int16_t* g_in_ring;
static bool g_has_input;
// Set by setup_output()/setup_input(). No initializers: a pointer
// initialized at compile time needs a 64-bit absolute relocation the
// ELF32 container can't hold.
static const char* g_out_name;
static const char* g_in_name;

// ---- MMIO ----

static uint8_t rd8(uint32_t r) { return *(volatile uint8_t*) (g_mmio + r); }
static uint16_t rd16(uint32_t r) { return *(volatile uint16_t*) (g_mmio + r); }
static uint32_t rd32(uint32_t r) { return *(volatile uint32_t*) (g_mmio + r); }
static void wr8(uint32_t r, uint8_t v) { *(volatile uint8_t*) (g_mmio + r) = v; }
static void wr16(uint32_t r, uint16_t v) { *(volatile uint16_t*) (g_mmio + r) = v; }
static void wr32(uint32_t r, uint32_t v) { *(volatile uint32_t*) (g_mmio + r) = v; }

// ~1 microsecond: a write to the POST diagnostic port, the classic
// ISA-bus delay.
static void delay_us(uint32_t us) {
    for (uint32_t i = 0; i < us; i++) {
        outb(0x80, 0);
    }
}

// ---- codec commands (CORB out, RIRB back) ----

static bool codec_send(uint32_t command, uint32_t* response) {
    uint16_t wp = (uint16_t) ((rd16(REG_CORBWP) + 1) % CORB_ENTRIES);
    g_corb[wp] = command;
    wr16(REG_CORBWP, wp);
    for (int spin = 0; spin < 100000; spin++) {
        uint16_t rirb_wp = rd16(REG_RIRBWP) & 0xFF;
        if (rirb_wp != g_rirb_read) {
            g_rirb_read = (uint16_t) ((g_rirb_read + 1) % RIRB_ENTRIES);
            uint64_t entry = g_rirb[g_rirb_read];
            wr8(REG_RIRBSTS, 0x05);  // clear response-interrupt/overrun status
            if (response != NULL) {
                *response = (uint32_t) entry;
            }
            return true;
        }
        delay_us(1);
    }
    return false;
}

static uint32_t verb(uint8_t nid, uint32_t v, uint32_t payload) {
    uint32_t r = 0;
    codec_send(((uint32_t) g_codec << 28) | ((uint32_t) nid << 20) | (v << 8) | (payload & 0xFF), &r);
    return r;
}

static uint32_t verb4(uint8_t nid, uint32_t v, uint32_t payload) {
    uint32_t r = 0;
    codec_send(((uint32_t) g_codec << 28) | ((uint32_t) nid << 20) | (v << 16) | (payload & 0xFFFF), &r);
    return r;
}

static uint32_t param(uint8_t nid, uint32_t p) {
    return verb(nid, VERB_GET_PARAM, p);
}

// ---- controller bring-up ----

static bool controller_reset(void) {
    wr32(REG_GCTL, rd32(REG_GCTL) & ~1u);  // enter reset
    for (int i = 0; i < 1000 && (rd32(REG_GCTL) & 1u) != 0; i++) {
        delay_us(10);
    }
    delay_us(100);
    wr32(REG_GCTL, rd32(REG_GCTL) | 1u);  // leave reset
    for (int i = 0; i < 1000 && (rd32(REG_GCTL) & 1u) == 0; i++) {
        delay_us(10);
    }
    if ((rd32(REG_GCTL) & 1u) == 0) {
        return false;
    }
    delay_us(1000);  // codecs need 521 us after reset to report in STATESTS
    return true;
}

static bool rings_init(void) {
    uint8_t* page = (uint8_t*) alloc_frames_contiguous(1);
    if (page == NULL) {
        return false;
    }
    for (int i = 0; i < 4096; i++) {
        page[i] = 0;
    }
    g_corb = (uint32_t*) page;              // 256 x 4 bytes = 1 KB
    g_rirb = (uint64_t*) (page + 2048);     // 256 x 8 bytes = 2 KB
    uint64_t corb_phys = (uint64_t) g_corb;
    uint64_t rirb_phys = (uint64_t) g_rirb;

    wr8(REG_CORBCTL, 0);
    wr8(REG_RIRBCTL, 0);
    delay_us(100);
    wr32(REG_CORBLBASE, (uint32_t) corb_phys);
    wr32(REG_CORBUBASE, (uint32_t) (corb_phys >> 32));
    wr8(REG_CORBSIZE, 0x02);  // 256 entries
    wr16(REG_CORBWP, 0);
    wr16(REG_CORBRP, 0x8000);  // reset the read pointer...
    for (int i = 0; i < 1000 && (rd16(REG_CORBRP) & 0x8000) == 0; i++) {
        delay_us(1);
    }
    wr16(REG_CORBRP, 0);  // ...and take it out of reset
    for (int i = 0; i < 1000 && (rd16(REG_CORBRP) & 0x8000) != 0; i++) {
        delay_us(1);
    }
    wr32(REG_RIRBLBASE, (uint32_t) rirb_phys);
    wr32(REG_RIRBUBASE, (uint32_t) (rirb_phys >> 32));
    wr8(REG_RIRBSIZE, 0x02);
    wr16(REG_RIRBWP, 0x8000);  // reset the write pointer
    // Responses before the response interrupt: the maximum. QEMU stops
    // fetching commands once this many responses are pending, even with
    // the interrupt off.
    wr16(REG_RINTCNT, 0xFF);
    g_rirb_read = 0;
    wr8(REG_CORBCTL, 0x02);  // CORB DMA run
    wr8(REG_RIRBCTL, 0x02);  // RIRB DMA run (no interrupt)
    delay_us(100);
    return true;
}

// ---- the codec's widget graph ----

static void load_widgets(void) {
    uint32_t sub = param(g_afg, PARAM_NODE_COUNT);
    g_first_node = (uint8_t) (sub >> 16);
    g_node_count = (uint8_t) sub;
    if ((uint32_t) g_first_node + g_node_count > MAX_NODES) {
        g_node_count = (uint8_t) (MAX_NODES - g_first_node);
    }
    for (uint32_t n = g_first_node; n < (uint32_t) g_first_node + g_node_count; n++) {
        widget* w = &g_widgets[n];
        w->caps = param((uint8_t) n, PARAM_WIDGET_CAPS);
        w->type = (uint8_t) ((w->caps >> 20) & 0xF);
        w->pin_caps = w->type == WIDGET_PIN ? param((uint8_t) n, PARAM_PIN_CAPS) : 0;
        w->config = w->type == WIDGET_PIN ? verb((uint8_t) n, VERB_GET_CONFIG_DEFAULT, 0) : 0;
        w->conn_count = 0;
        if ((w->caps & (1u << 8)) == 0) {
            continue;  // no connection list
        }
        uint32_t len = param((uint8_t) n, PARAM_CONN_LEN);
        if ((len & 0x80) != 0) {
            continue;  // long-form (16-bit) entries: not used by real codecs' audio paths
        }
        uint32_t count = len & 0x7F;
        for (uint32_t i = 0; i < count && w->conn_count < MAX_CONN; i += 4) {
            uint32_t entries = verb((uint8_t) n, VERB_GET_CONN_LIST, i);
            for (uint32_t k = 0; k < 4 && i + k < count && w->conn_count < MAX_CONN; k++) {
                w->conn[w->conn_count++] = (uint8_t) (entries >> (k * 8));
            }
        }
    }
}

// Depth-first from `from` along connection lists to a widget of `target`
// type; path[0] = from ... path[depth] = the target. Returns the length.
static int find_path(uint8_t from, uint8_t target, uint8_t* path, int depth) {
    if (depth >= PATH_MAX || from < g_first_node || from >= g_first_node + g_node_count) {
        return 0;
    }
    path[depth] = from;
    const widget* w = &g_widgets[from];
    if (depth > 0 && w->type == target) {
        return depth + 1;
    }
    if (depth > 0 && w->type != WIDGET_MIXER && w->type != WIDGET_SELECTOR) {
        return 0;  // only mixers and selectors pass audio through
    }
    for (int i = 0; i < w->conn_count; i++) {
        int n = find_path(w->conn[i], target, path, depth + 1);
        if (n > 0) {
            return n;
        }
    }
    return 0;
}

static int conn_index(uint8_t nid, uint8_t source) {
    const widget* w = &g_widgets[nid];
    for (int i = 0; i < w->conn_count; i++) {
        if (w->conn[i] == source) {
            return i;
        }
    }
    return 0;
}

// Unmutes a widget's amps at their 0 dB step (amp caps bits 6:0). For an
// input amp, `index` is the connection the audio arrives on.
static void unmute(uint8_t nid, bool output, int index) {
    uint32_t caps = param(nid, output ? PARAM_OUT_AMP_CAPS : PARAM_IN_AMP_CAPS);
    if (caps == 0) {
        caps = param(g_afg, output ? PARAM_OUT_AMP_CAPS : PARAM_IN_AMP_CAPS);  // the group's default
    }
    uint32_t gain = caps & 0x7F;
    uint32_t payload = (output ? 0x8000u : 0x4000u) | 0x3000u | ((uint32_t) (index & 0xF) << 8) | gain;
    verb4(nid, VERB4_SET_AMP, payload);
}

// Sets up every widget on the path pin ... converter: power, connection
// selects, amps. `output`: audio flows path[n-1] (DAC) -> path[0] (pin).
static void configure_path(const uint8_t* path, int n, bool output) {
    for (int i = 0; i < n; i++) {
        uint8_t nid = path[i];
        verb(nid, VERB_SET_POWER, 0);  // D0
        const widget* w = &g_widgets[nid];
        if (i + 1 < n) {
            // path[i] takes its audio from path[i+1] (playback) or feeds
            // path[i+1] (capture) - either way, path[i+1] is upstream of
            // path[i] in the connection-list sense only for playback.
            uint8_t source = path[i + 1];
            int idx = conn_index(nid, source);
            if (w->conn_count > 1 && w->type != WIDGET_MIXER) {
                verb(nid, VERB_SET_CONN_SELECT, (uint32_t) idx);
            }
            if ((w->caps & (1u << 1)) != 0) {  // input amp present
                unmute(nid, false, idx);
            }
        }
        if ((w->caps & (1u << 2)) != 0) {  // output amp present
            unmute(nid, true, 0);
        }
    }
    (void) output;
}

static const char* pin_kind(uint32_t config) {
    switch ((config >> 20) & 0xF) {
    case 0x0: return "Line out";
    case 0x1: return "Speaker";
    case 0x2: return "Headphones";
    case 0x8: return "Line in";
    case 0xA: return "Microphone";
    default: return "Audio jack";
    }
}

// Output: a pin that can drive audio and is wired to something (config
// default connectivity != "no physical connection"), best a speaker or
// line out, with a path back to a DAC.
static bool setup_output(void) {
    int best_rank = -1;
    uint8_t best_path[PATH_MAX];
    int best_len = 0;
    uint8_t best_pin = 0;
    for (uint32_t n = g_first_node; n < (uint32_t) g_first_node + g_node_count; n++) {
        const widget* w = &g_widgets[n];
        if (w->type != WIDGET_PIN || (w->pin_caps & (1u << 4)) == 0 || (w->config >> 30) == 1) {
            continue;
        }
        uint32_t device = (w->config >> 20) & 0xF;
        int rank = device == 0x1 ? 3 : (device == 0x0 ? 2 : (device == 0x2 ? 1 : 0));
        uint8_t path[PATH_MAX];
        int len = find_path((uint8_t) n, WIDGET_OUTPUT, path, 0);
        if (len > 0 && rank > best_rank) {
            best_rank = rank;
            best_len = len;
            best_pin = (uint8_t) n;
            for (int i = 0; i < len; i++) {
                best_path[i] = path[i];
            }
        }
    }
    if (best_len == 0) {
        return false;
    }
    configure_path(best_path, best_len, true);
    verb(best_pin, VERB_SET_PIN_CTL, 0x40 | (((g_widgets[best_pin].config >> 20) & 0xF) == 0x2 ? 0x80 : 0));
    if ((g_widgets[best_pin].pin_caps & (1u << 16)) != 0) {
        verb(best_pin, VERB_SET_EAPD, 0x02);  // external amplifier on
    }
    uint8_t dac = best_path[best_len - 1];
    verb(dac, VERB_SET_STREAM, OUT_STREAM_TAG << 4);
    verb4(dac, VERB4_SET_FORMAT, STREAM_FORMAT);
    g_out_name = pin_kind(g_widgets[best_pin].config);
    return true;
}

// Input: an ADC whose connections reach a mic (best) or line-in pin.
static bool setup_input(void) {
    int best_rank = -1;
    uint8_t best_path[PATH_MAX];
    int best_len = 0;
    for (uint32_t n = g_first_node; n < (uint32_t) g_first_node + g_node_count; n++) {
        if (g_widgets[n].type != WIDGET_INPUT) {
            continue;
        }
        const widget* adc = &g_widgets[n];
        for (int c = 0; c < adc->conn_count; c++) {
            uint8_t path[PATH_MAX];
            path[0] = (uint8_t) n;
            int len = find_path(adc->conn[c], WIDGET_PIN, path, 1);
            if (len == 0) {
                continue;
            }
            const widget* pin = &g_widgets[path[len - 1]];
            if ((pin->pin_caps & (1u << 5)) == 0 || (pin->config >> 30) == 1) {
                continue;
            }
            uint32_t device = (pin->config >> 20) & 0xF;
            int rank = device == 0xA ? 2 : (device == 0x8 ? 1 : 0);
            if (rank > best_rank) {
                best_rank = rank;
                best_len = len;
                for (int i = 0; i < len; i++) {
                    best_path[i] = path[i];
                }
            }
        }
    }
    if (best_len == 0) {
        return false;
    }
    // best_path: ADC, ..., pin. Each widget takes its audio from the next.
    configure_path(best_path, best_len, false);
    uint8_t pin = best_path[best_len - 1];
    uint32_t vref = (g_widgets[pin].pin_caps >> 8) & 0xFF;
    verb(pin, VERB_SET_PIN_CTL, 0x20 | ((vref & 0x04) != 0 ? 0x04 : 0));  // in enable (+ VREF 80% for a mic)
    uint8_t adc = best_path[0];
    verb(adc, VERB_SET_STREAM, IN_STREAM_TAG << 4);
    verb4(adc, VERB4_SET_FORMAT, STREAM_FORMAT);
    g_in_name = pin_kind(g_widgets[pin].config);
    return true;
}

// ---- DMA streams ----

// One cyclic stream: a ring of HDA_RING_BYTES split over BDL_ENTRIES
// buffer descriptors, started running.
static int16_t* start_stream(uint32_t sd, uint32_t tag) {
    uint32_t pages = HDA_RING_BYTES / 4096;
    uint8_t* ring = (uint8_t*) alloc_frames_contiguous(pages);
    bdl_entry* bdl = (bdl_entry*) alloc_frames_contiguous(1);
    if (ring == NULL || bdl == NULL) {
        return NULL;
    }
    for (uint32_t i = 0; i < HDA_RING_BYTES; i++) {
        ring[i] = 0;
    }
    for (int i = 0; i < BDL_ENTRIES; i++) {
        bdl[i].address = (uint64_t) ring + (uint64_t) i * (HDA_RING_BYTES / BDL_ENTRIES);
        bdl[i].length = HDA_RING_BYTES / BDL_ENTRIES;
        bdl[i].flags = 0;
    }
    // Stream reset in, then out.
    wr8(sd + SD_CTL, 0x01);
    for (int i = 0; i < 1000 && (rd8(sd + SD_CTL) & 1) == 0; i++) {
        delay_us(1);
    }
    wr8(sd + SD_CTL, 0x00);
    for (int i = 0; i < 1000 && (rd8(sd + SD_CTL) & 1) != 0; i++) {
        delay_us(1);
    }
    wr32(sd + SD_BDPL, (uint32_t) (uint64_t) bdl);
    wr32(sd + SD_BDPU, (uint32_t) ((uint64_t) bdl >> 32));
    wr32(sd + SD_CBL, HDA_RING_BYTES);
    wr16(sd + SD_LVI, BDL_ENTRIES - 1);
    wr16(sd + SD_FMT, STREAM_FORMAT);
    wr8(sd + SD_CTL + 2, (uint8_t) (tag << 4));  // stream number
    wr8(sd + SD_STS, 0x1C);                       // clear status
    wr8(sd + SD_CTL, 0x02);                       // run
    return (int16_t*) ring;
}

bool hda_init(void) {
    pci_enumerate();
    int found = -1;
    for (int i = 0; i < g_pci_device_count; i++) {
        if (g_pci_devices[i].class_code == 0x04 && g_pci_devices[i].subclass == 0x03) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        return false;
    }
    pci_device* dev = &g_pci_devices[found];
    uint32_t command = pci_config_read_dword(dev->bus, dev->device, dev->function, 0x04);
    pci_config_write_dword(dev->bus, dev->device, dev->function, 0x04, command | 0x06);  // memory + bus master
    uint32_t bar0 = pci_config_read_dword(dev->bus, dev->device, dev->function, 0x10);
    uint64_t phys = bar0 & ~0xFu;
    if ((bar0 & 0x6) == 0x4) {  // 64-bit BAR
        phys |= (uint64_t) pci_config_read_dword(dev->bus, dev->device, dev->function, 0x14) << 32;
    }
    if (phys == 0) {
        return false;
    }
    for (uint64_t p = 0; p < HDA_MMIO_PAGES; p++) {
        if (!map_page(HDA_MMIO_VADDR + p * 4096, phys + p * 4096, 0x02 | 0x10 | PAGE_NX)) {  // + cache disable
            return false;
        }
    }
    g_mmio = (volatile uint8_t*) HDA_MMIO_VADDR;
    if (!controller_reset() || !rings_init()) {
        return false;
    }
    uint16_t codecs = rd16(REG_STATESTS);
    g_codec = 0;
    while (g_codec < 15 && (codecs & (1u << g_codec)) == 0) {
        g_codec++;
    }
    if (g_codec == 15) {
        return false;  // no codec answered
    }
    wr16(REG_STATESTS, codecs);
    g_codec_id = param(0, PARAM_VENDOR_ID);
    // The audio function group among the root's sub-nodes.
    uint32_t root = param(0, PARAM_NODE_COUNT);
    g_afg = 0;
    for (uint32_t n = root >> 16; n < (root >> 16) + (root & 0xFF); n++) {
        if ((param((uint8_t) n, PARAM_FG_TYPE) & 0xFF) == 0x01) {
            g_afg = (uint8_t) n;
            break;
        }
    }
    if (g_afg == 0) {
        return false;
    }
    verb(g_afg, VERB_SET_POWER, 0);
    load_widgets();
    if (!setup_output()) {
        return false;
    }
    uint16_t gcap = rd16(REG_GCAP);
    uint32_t input_streams = (gcap >> 8) & 0xF;
    uint32_t output_streams = (gcap >> 12) & 0xF;
    if (output_streams == 0) {
        return false;
    }
    g_out_sd = REG_SD_BASE + input_streams * SD_SIZE;  // the first output stream
    g_in_sd = REG_SD_BASE;                             // the first input stream
    g_out_ring = start_stream(g_out_sd, OUT_STREAM_TAG);
    if (g_out_ring == NULL) {
        return false;
    }
    if (input_streams > 0 && setup_input()) {
        g_in_ring = start_stream(g_in_sd, IN_STREAM_TAG);
        g_has_input = g_in_ring != NULL;
    }
    g_present = true;
    device_manager_bind(dev->node, "Intel HD Audio");
    serial_print("hda: codec ");
    serial_print_hex(g_codec_id);
    serial_print(" output ");
    serial_print(hda_output_name());
    serial_print(" input ");
    serial_print(hda_input_name());
    serial_print("\n");
    return true;
}

bool hda_present(void) {
    return g_present;
}

bool hda_has_input(void) {
    return g_has_input;
}

int16_t* hda_out_ring(void) {
    return g_out_ring;
}

uint32_t hda_out_position(void) {
    return g_present ? rd32(g_out_sd + SD_LPIB) % HDA_RING_BYTES : 0;
}

const int16_t* hda_in_ring(void) {
    return g_in_ring;
}

uint32_t hda_in_position(void) {
    return g_has_input ? rd32(g_in_sd + SD_LPIB) % HDA_RING_BYTES : 0;
}

uint32_t hda_codec_id(void) {
    return g_codec_id;
}

const char* hda_output_name(void) {
    return g_out_name != NULL ? g_out_name : "None";
}

const char* hda_input_name(void) {
    return g_in_name != NULL ? g_in_name : "None";
}
