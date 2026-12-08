// The audio subsystem: streams, the mixer, capture - see audio.h.

#include "audio.h"
#include "../drivers/sound/hda.h"
#include "../mm/heap/heap.h"

#define STREAM_QUEUE_BYTES 262144  // per stream: ~1.4 s of 48 kHz stereo 16-bit - room for a
                                   // player to ride out a busy second (its decoder thread
                                   // waits on the big kernel lock behind other apps' redraws)
#define CAPTURE_RING_BYTES 65536
// The mixer keeps this much (~120 ms) queued in the card's ring: enough
// to ride out late timer ticks and a controller that fetches in bursts
// (QEMU's intel-hda moves tens of milliseconds at a time), short enough
// that volume changes and new sounds still start promptly.
#define MIX_LEAD_BYTES 23040
#define MIX_CHUNK_FRAMES 64

typedef struct {
    bool used;
    int owner_process;
    uint32_t rate;
    uint32_t channels;
    uint32_t bits;
    uint32_t frame_bytes;
    uint32_t step;      // source frames per output frame, 16.16
    uint32_t frac;      // position between queue frames, 16.16
    uint32_t volume;
    bool paused;
    uint8_t* queue;
    uint32_t read_pos;   // byte counters; the queue index is mod STREAM_QUEUE_BYTES
    uint32_t write_pos;
} audio_stream;

typedef struct {
    bool used;
    uint32_t read_pos;  // into the capture ring's byte counter
} audio_recorder;

static audio_stream g_streams[AUDIO_STREAMS];
static audio_recorder g_recorders[AUDIO_RECORDERS];
static bool g_ready;
static uint32_t g_out_write;   // next byte of the card's output ring the mixer fills
static uint32_t g_out_cleared; // the ring is silent from here up to the hardware's position
static uint32_t g_in_read;     // next byte of the card's input ring to drain
static int16_t* g_capture;     // CAPTURE_RING_BYTES
static uint32_t g_capture_total;
static uint32_t g_master = 80;
static bool g_muted;
static uint32_t g_out_peak;
static uint32_t g_in_peak;

// The mixer runs from the timer interrupt without the big kernel lock
// (a CPU holding it for a long disk read or redraw would otherwise stall
// the card's feed), so stream and capture state has its own lock. Taken
// with interrupts off: the timer tick on this CPU must not spin on a lock
// its own interrupted code holds.
static volatile uint32_t g_audio_lock;

static uint64_t audio_lock(void) {
    uint64_t saved_flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(saved_flags) : : "memory");
    while (__atomic_exchange_n(&g_audio_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        __asm__ volatile("pause");
    }
    return saved_flags;
}

static void audio_unlock(uint64_t saved_flags) {
    __atomic_store_n(&g_audio_lock, 0, __ATOMIC_RELEASE);
    if ((saved_flags & 0x200) != 0) {
        __asm__ volatile("sti" : : : "memory");
    }
}

void audio_init(void) {
    if (!hda_present()) {
        return;
    }
    g_capture = (int16_t*) kalloc(CAPTURE_RING_BYTES);
    g_out_write = hda_out_position();
    g_out_cleared = g_out_write;
    g_in_read = hda_in_position();
    g_ready = g_capture != NULL;
}

bool audio_available(void) {
    return g_ready;
}

// ---- streams ----

static bool valid_stream(int slot) {
    return slot >= 0 && slot < AUDIO_STREAMS && g_streams[slot].used;
}

int audio_stream_open(int owner_process, uint32_t rate, uint32_t channels, uint32_t bits) {
    if (!g_ready || rate < 8000 || rate > 48000 || (channels != 1 && channels != 2) || (bits != 8 && bits != 16)) {
        return -1;
    }
    uint8_t* queue = (uint8_t*) kalloc(STREAM_QUEUE_BYTES);
    if (queue == NULL) {
        return -1;
    }
    uint64_t flags = audio_lock();
    int slot = -1;
    for (int i = 0; i < AUDIO_STREAMS && slot < 0; i++) {
        if (!g_streams[i].used) {
            slot = i;
        }
    }
    if (slot < 0) {
        audio_unlock(flags);
        kfree(queue);
        return -1;
    }
    audio_stream* s = &g_streams[slot];
    s->owner_process = owner_process;
    s->rate = rate;
    s->channels = channels;
    s->bits = bits;
    s->frame_bytes = channels * bits / 8;
    s->step = (uint32_t) (((uint64_t) rate << 16) / HDA_RATE);
    s->frac = 0;
    s->volume = AUDIO_VOLUME_MAX;
    s->paused = false;
    s->queue = queue;
    s->read_pos = 0;
    s->write_pos = 0;
    s->used = true;
    audio_unlock(flags);
    return slot;
}

void audio_stream_close(int slot) {
    if (!valid_stream(slot)) {
        return;
    }
    uint64_t flags = audio_lock();
    uint8_t* queue = g_streams[slot].queue;
    g_streams[slot].used = false;
    g_streams[slot].queue = NULL;
    audio_unlock(flags);
    kfree(queue);
}

uint32_t audio_stream_write(int slot, const uint8_t* data, uint32_t len) {
    if (!valid_stream(slot)) {
        return 0;
    }
    uint64_t flags = audio_lock();
    audio_stream* s = &g_streams[slot];
    uint32_t free_bytes = STREAM_QUEUE_BYTES - (s->write_pos - s->read_pos);
    uint32_t n = len < free_bytes ? len : free_bytes;
    n -= n % s->frame_bytes;  // whole frames only
    for (uint32_t i = 0; i < n; i++) {
        s->queue[(s->write_pos + i) % STREAM_QUEUE_BYTES] = data[i];
    }
    s->write_pos += n;
    audio_unlock(flags);
    return n;
}

uint32_t audio_stream_queued(int slot) {
    return valid_stream(slot) ? g_streams[slot].write_pos - g_streams[slot].read_pos : 0;
}

void audio_stream_set_volume(int slot, uint32_t volume) {
    if (valid_stream(slot)) {
        g_streams[slot].volume = volume > AUDIO_VOLUME_MAX ? AUDIO_VOLUME_MAX : volume;
    }
}

void audio_stream_set_paused(int slot, bool paused) {
    if (valid_stream(slot)) {
        g_streams[slot].paused = paused;
    }
}

void audio_stream_flush(int slot) {
    if (valid_stream(slot)) {
        uint64_t flags = audio_lock();
        g_streams[slot].read_pos = g_streams[slot].write_pos;
        g_streams[slot].frac = 0;
        audio_unlock(flags);
    }
}

int audio_active_streams(void) {
    int n = 0;
    for (int i = 0; i < AUDIO_STREAMS; i++) {
        if (g_streams[i].used && !g_streams[i].paused && g_streams[i].write_pos != g_streams[i].read_pos) {
            n++;
        }
    }
    return n;
}

// Frame k (counted from the read position) as 16-bit left/right.
static void frame_at(const audio_stream* s, uint32_t k, int32_t* l, int32_t* r) {
    uint32_t at = s->read_pos + k * s->frame_bytes;
    if (s->bits == 8) {
        *l = ((int32_t) s->queue[at % STREAM_QUEUE_BYTES] - 128) << 8;
        *r = s->channels == 2 ? ((int32_t) s->queue[(at + 1) % STREAM_QUEUE_BYTES] - 128) << 8 : *l;
        return;
    }
    uint32_t i0 = at % STREAM_QUEUE_BYTES;
    *l = (int16_t) ((uint16_t) s->queue[i0] | ((uint16_t) s->queue[(i0 + 1) % STREAM_QUEUE_BYTES] << 8));
    if (s->channels == 2) {
        uint32_t i1 = (at + 2) % STREAM_QUEUE_BYTES;
        *r = (int16_t) ((uint16_t) s->queue[i1] | ((uint16_t) s->queue[(i1 + 1) % STREAM_QUEUE_BYTES] << 8));
    } else {
        *r = *l;
    }
}

// One stream's contribution to the next output frame (linear
// interpolation between queue frames), advancing it. False if starved.
static bool stream_next(audio_stream* s, int32_t* l, int32_t* r) {
    uint32_t avail = (s->write_pos - s->read_pos) / s->frame_bytes;
    uint32_t i = s->frac >> 16;
    if (i >= avail) {
        return false;
    }
    int32_t l0;
    int32_t r0;
    frame_at(s, i, &l0, &r0);
    int32_t l1 = l0;
    int32_t r1 = r0;
    if (i + 1 < avail) {
        frame_at(s, i + 1, &l1, &r1);
    }
    int32_t f = (int32_t) (s->frac & 0xFFFF);
    *l = l0 + (int32_t) (((int64_t) (l1 - l0) * f) >> 16);
    *r = r0 + (int32_t) (((int64_t) (r1 - r0) * f) >> 16);
    s->frac += s->step;
    uint32_t consumed = s->frac >> 16;
    if (consumed > avail) {
        consumed = avail;
    }
    s->read_pos += consumed * s->frame_bytes;
    s->frac &= 0xFFFF;
    return true;
}

static int16_t clip(int32_t v) {
    return (int16_t) (v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}

static uint32_t magnitude(int32_t v) {
    return (uint32_t) (v < 0 ? -v : v);
}

// Mixes `frames` frames into the card's ring at g_out_write.
static void mix(uint32_t frames) {
    int16_t* ring = hda_out_ring();
    uint32_t peak = 0;
    for (uint32_t f = 0; f < frames; f++) {
        int32_t acc_l = 0;
        int32_t acc_r = 0;
        for (int i = 0; i < AUDIO_STREAMS; i++) {
            audio_stream* s = &g_streams[i];
            int32_t l;
            int32_t r;
            if (s->used && !s->paused && stream_next(s, &l, &r)) {
                acc_l += l * (int32_t) s->volume / AUDIO_VOLUME_MAX;
                acc_r += r * (int32_t) s->volume / AUDIO_VOLUME_MAX;
            }
        }
        int32_t master = g_muted ? 0 : (int32_t) g_master;
        int16_t out_l = clip(acc_l * master / AUDIO_VOLUME_MAX);
        int16_t out_r = clip(acc_r * master / AUDIO_VOLUME_MAX);
        uint32_t index = g_out_write / 2;
        ring[index] = out_l;
        ring[index + 1] = out_r;
        g_out_write = (g_out_write + HDA_FRAME_BYTES) % HDA_RING_BYTES;
        uint32_t m = magnitude(out_l) > magnitude(out_r) ? magnitude(out_l) : magnitude(out_r);
        peak = m > peak ? m : peak;
    }
    g_out_peak = peak;
}

static void drain_capture(void) {
    if (!hda_has_input()) {
        return;
    }
    const int16_t* ring = hda_in_ring();
    uint32_t pos = hda_in_position();
    uint32_t peak = 0;
    bool any = false;
    while (g_in_read != pos) {
        int16_t sample = ring[g_in_read / 2];
        g_capture[(g_capture_total % CAPTURE_RING_BYTES) / 2] = sample;
        g_capture_total += 2;
        uint32_t m = magnitude(sample);
        peak = m > peak ? m : peak;
        any = true;
        g_in_read = (g_in_read + 2) % HDA_RING_BYTES;
    }
    if (any) {
        g_in_peak = peak;
    }
}

void audio_tick(void) {
    if (!g_ready) {
        return;
    }
    uint64_t flags = audio_lock();
    uint32_t hw = hda_out_position();
    // Silence what the card has already played: if the mixer then stalls
    // (a long stretch with timer interrupts off), the card runs out of
    // the mixed lead into silence instead of looping the old ring contents.
    int16_t* ring = hda_out_ring();
    while (g_out_cleared != hw) {
        ring[g_out_cleared / 2] = 0;
        g_out_cleared = (g_out_cleared + 2) % HDA_RING_BYTES;
    }
    uint32_t ahead = (g_out_write + HDA_RING_BYTES - hw) % HDA_RING_BYTES;
    if (ahead > HDA_RING_BYTES / 2) {
        // The hardware overtook the mixer (a long stall): restart just
        // ahead of it rather than refill a stale half ring.
        g_out_write = hw;
        ahead = 0;
    }
    while (ahead < MIX_LEAD_BYTES) {
        mix(MIX_CHUNK_FRAMES);
        ahead += MIX_CHUNK_FRAMES * HDA_FRAME_BYTES;
    }
    drain_capture();
    audio_unlock(flags);
}

// ---- recording ----

int audio_record_open(void) {
    if (!g_ready || !hda_has_input()) {
        return -1;
    }
    uint64_t flags = audio_lock();
    for (int i = 0; i < AUDIO_RECORDERS; i++) {
        if (!g_recorders[i].used) {
            g_recorders[i].used = true;
            g_recorders[i].read_pos = g_capture_total;
            audio_unlock(flags);
            return i;
        }
    }
    audio_unlock(flags);
    return -1;
}

void audio_record_close(int slot) {
    if (slot >= 0 && slot < AUDIO_RECORDERS) {
        g_recorders[slot].used = false;
    }
}

uint32_t audio_record_read(int slot, uint8_t* out, uint32_t len) {
    if (slot < 0 || slot >= AUDIO_RECORDERS || !g_recorders[slot].used) {
        return 0;
    }
    uint64_t flags = audio_lock();
    audio_recorder* rec = &g_recorders[slot];
    if (g_capture_total - rec->read_pos > CAPTURE_RING_BYTES) {
        rec->read_pos = g_capture_total - CAPTURE_RING_BYTES;  // fell behind: the oldest still kept
    }
    uint32_t n = g_capture_total - rec->read_pos;
    n = n < len ? n : len;
    n -= n % HDA_FRAME_BYTES;
    const uint8_t* ring = (const uint8_t*) g_capture;
    for (uint32_t i = 0; i < n; i++) {
        out[i] = ring[(rec->read_pos + i) % CAPTURE_RING_BYTES];
    }
    rec->read_pos += n;
    audio_unlock(flags);
    return n;
}

// ---- master ----

void audio_set_master(uint32_t volume, bool muted) {
    g_master = volume > AUDIO_VOLUME_MAX ? AUDIO_VOLUME_MAX : volume;
    g_muted = muted;
}

uint32_t audio_master_volume(void) {
    return g_master;
}

bool audio_master_muted(void) {
    return g_muted;
}

uint32_t audio_output_peak(void) {
    return g_out_peak;
}

uint32_t audio_input_peak(void) {
    return g_in_peak;
}
