#pragma once
#include "core.h"
#include "sync.h"
#include "vfs.h"

// The MiniC audio API (Faza II point 26) - wraps syscalls 164-169 of the
// kernel's audio subsystem (kernel/audio/audio.h):
//
//   int s = gt_audio_open(44100, 2, 16);   // a playback stream
//   gt_audio_write(s, pcm, bytes);          // queue (blocks while full)
//   gt_audio_close(s);                      // or just exit
//
// Streams of any format 8000..48000 Hz, mono/stereo, u8/s16 are mixed
// together, resampled to the card's 48 kHz. Recording gives 48 kHz 16-bit
// stereo from the microphone/line in.

#define GT_AUDIO_VOLUME_MAX 100
#define GT_AUDIO_SOUND_PATH "/system/sound.cfg"
#define GT_AUDIO_SOUND_NAME "sound.cfg"  // gt_fs_delete takes the MiniFS-relative name

typedef struct __attribute__((packed)) {
    uint8_t present;
    uint8_t has_input;
    uint8_t muted;
    uint8_t active_streams;
    uint32_t master_volume;
    uint32_t codec_id;
    uint32_t output_peak;  // 0..32767, what was last played
    uint32_t input_peak;   // 0..32767, what was last captured
    char output_name[24];
    char input_name[24];
} gt_audio_info;

// A playback stream handle, or -1 (no sound card, bad format, all busy).
static __attribute__((unused)) int gt_audio_open(uint32_t rate, uint32_t channels, uint32_t bits) {
    uint64_t r = gt_syscall(164, rate, channels | (bits << 8), 0);
    return r == (uint64_t) -1 ? -1 : (int) r;
}

// Queues what fits right now; returns the byte count (whole frames).
static __attribute__((unused)) uint32_t gt_audio_write_some(int stream, const void* data, uint32_t len) {
    uint64_t r = gt_syscall(165, (uint64_t) stream, (uint64_t) data, len);
    return r == (uint64_t) -1 ? 0 : (uint32_t) r;
}

// Queues all of it, sleeping while the stream's queue is full. False if
// the stream is gone.
static __attribute__((unused)) bool gt_audio_write(int stream, const void* data, uint32_t len) {
    const uint8_t* p = (const uint8_t*) data;
    while (len > 0) {
        uint64_t r = gt_syscall(165, (uint64_t) stream, (uint64_t) p, len);
        if (r == (uint64_t) -1) {
            return false;
        }
        if (r == 0) {
            gt_sleep_ticks(1);
            continue;
        }
        p += r;
        len -= (uint32_t) r;
    }
    return true;
}

// Bytes still queued in the stream (0 = everything has been played out
// to the card).
static __attribute__((unused)) uint32_t gt_audio_queued(int stream) {
    uint64_t r = gt_syscall(166, (uint64_t) stream, 3, 0);
    return r == (uint64_t) -1 ? 0 : (uint32_t) r;
}

static __attribute__((unused)) void gt_audio_set_volume(int stream, uint32_t volume) {
    gt_syscall(166, (uint64_t) stream, 0, volume);
}

static __attribute__((unused)) void gt_audio_pause(int stream, bool paused) {
    gt_syscall(166, (uint64_t) stream, 1, paused ? 1 : 0);
}

// Drops what's queued (seeking).
static __attribute__((unused)) void gt_audio_flush(int stream) {
    gt_syscall(166, (uint64_t) stream, 2, 0);
}

// Waits until the stream has played everything queued.
static __attribute__((unused)) void gt_audio_drain(int stream) {
    while (gt_audio_queued(stream) > 0) {
        gt_sleep_ticks(2);
    }
}

static __attribute__((unused)) void gt_audio_close(int stream) {
    gt_handle_close(stream);
}

static __attribute__((unused)) bool gt_audio_get_info(gt_audio_info* out) {
    return gt_syscall(167, (uint64_t) out, 0, 0) == 0;
}

// The master volume and mute (root only).
static __attribute__((unused)) bool gt_audio_set_master(uint32_t volume, bool muted) {
    return gt_syscall(168, volume, muted ? 1 : 0, 0) == 0;
}

// /system/sound.cfg: two uint32 - master volume, muted. The desktop shell
// applies it at boot; Settings > Sound writes it.
static __attribute__((unused)) void gt_audio_apply_saved_master(void) {
    uint32_t saved[2];
    if (gt_vfs_read(GT_AUDIO_SOUND_PATH, (uint8_t*) saved, sizeof(saved)) == (int) sizeof(saved)
        && saved[0] <= GT_AUDIO_VOLUME_MAX) {
        gt_audio_set_master(saved[0], saved[1] != 0);
    }
}

// cos(2*pi*freq/rate) in Q14, from its Taylor series - integer only (apps
// build with -mgeneral-regs-only: no floating point). Accurate while the
// step stays under ~0.6 rad (freq below ~rate/10).
static __attribute__((unused)) int32_t gt_audio_cos_q14(uint32_t freq, uint32_t rate) {
    int64_t x = (int64_t) freq * 2 * 51472 / rate;  // pi ~ 51472/16384
    int64_t x2 = x * x >> 14;
    int64_t x4 = x2 * x2 >> 14;
    int64_t x6 = x4 * x2 >> 14;
    return (int32_t) (16384 - x2 / 2 + x4 / 24 - x6 / 720);
}

// `count` mono 16-bit samples of a sine at `freq` Hz, peak `amplitude`,
// with a short fade-in and a decay to silence (a plucked note, no clicks).
// The oscillator y[n] = 2cos(w)*y[n-1] - y[n-2]: no sin() needed.
static __attribute__((unused)) void gt_audio_tone(int16_t* out, uint32_t count, uint32_t rate, uint32_t freq,
                                                  int32_t amplitude) {
    int64_t c = 2 * gt_audio_cos_q14(freq, rate);
    int64_t w = (int64_t) freq * 2 * 51472 / rate;
    int64_t prev = 0;
    int64_t cur = (int64_t) amplitude * (w - (w * w >> 14) * w / 6 / 16384) >> 14;  // A*sin(w)
    for (uint32_t i = 0; i < count; i++) {
        int64_t next = (c * cur >> 14) - prev;
        prev = cur;
        cur = next;
        int64_t env = i < 200 ? (int64_t) i * 256 / 200 : (int64_t) (count - i) * 256 / count;
        out[i] = (int16_t) (prev * env / 256);
    }
}

// A recording handle (48 kHz 16-bit stereo), or -1.
static __attribute__((unused)) int gt_audio_record_open(void) {
    uint64_t r = gt_syscall(169, 0, 0, 0);
    return r == (uint64_t) -1 ? -1 : (int) r;
}

// What was captured since the last read, up to max bytes. Never blocks.
static __attribute__((unused)) uint32_t gt_audio_record_read(int recorder, void* out, uint32_t max) {
    uint64_t r = gt_syscall(165, (uint64_t) recorder, (uint64_t) out, max);
    return r == (uint64_t) -1 ? 0 : (uint32_t) r;
}
