// WAV (RIFF/WAVE) reader for the Media Player: PCM 8/16/24/32-bit and
// IEEE float 32-bit, WAVE_FORMAT_EXTENSIBLE included, 1..8 channels.
// Output is what the audio API takes: s16, mono or stereo (the first two
// channels of a multichannel file), 8000..48000 Hz - 88.2/96/176.4/192 kHz
// files are decimated by 2 or 4 (averaging), floats are converted with
// integer arithmetic only (no FPU in ring3).

#pragma once
#include <stdbool.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

#define WAV_PCM 1
#define WAV_FLOAT 3
#define WAV_EXTENSIBLE 0xFFFE

typedef struct {
    uint32_t format;       // WAV_PCM or WAV_FLOAT
    uint32_t channels;     // in the file
    uint32_t rate;         // in the file
    uint32_t bits;
    uint32_t block_align;  // bytes per frame in the file
    uint32_t data_offset;
    uint32_t frames;       // in the file
    uint32_t decimate;     // 1, 2 or 4
    uint32_t out_rate;     // rate / decimate
    uint32_t out_channels; // 1 or 2
} wav_info;

static uint32_t wav_le16(const uint8_t* p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8);
}

static uint32_t wav_le32(const uint8_t* p) {
    return wav_le16(p) | (wav_le16(p + 2) << 16);
}

static bool wav_tag(const uint8_t* p, const char* t) {
    return p[0] == t[0] && p[1] == t[1] && p[2] == t[2] && p[3] == t[3];
}

static bool wav_is_wav(const uint8_t* d, uint32_t size) {
    return size >= 12 && wav_tag(d, "RIFF") && wav_tag(d + 8, "WAVE");
}

static bool wav_parse(const uint8_t* d, uint32_t size, wav_info* w, const char** why) {
    if (!wav_is_wav(d, size)) {
        *why = "Not a WAV file.";
        return false;
    }
    bool have_fmt = false;
    uint32_t pos = 12;
    while (pos + 8 <= size) {
        uint32_t len = wav_le32(d + pos + 4);
        const uint8_t* body = d + pos + 8;
        uint32_t avail = size - pos - 8;
        if (wav_tag(d + pos, "fmt ")) {
            if (len < 16 || len > avail) {
                break;
            }
            w->format = wav_le16(body);
            w->channels = wav_le16(body + 2);
            w->rate = wav_le32(body + 4);
            w->block_align = wav_le16(body + 12);
            w->bits = wav_le16(body + 14);
            if (w->format == WAV_EXTENSIBLE && len >= 26) {
                w->format = wav_le16(body + 24);  // the subformat GUID's first two bytes
            }
            have_fmt = true;
        } else if (wav_tag(d + pos, "data")) {
            if (!have_fmt) {
                break;
            }
            w->data_offset = pos + 8;
            uint32_t bytes = len > avail ? avail : len;  // a truncated file plays what's there
            if (w->format != WAV_PCM && w->format != WAV_FLOAT) {
                *why = "Compressed WAV formats aren't supported (PCM and float only).";
                return false;
            }
            bool bits_ok = w->format == WAV_PCM ? (w->bits == 8 || w->bits == 16 || w->bits == 24 || w->bits == 32)
                                                : w->bits == 32;
            if (!bits_ok || w->channels == 0 || w->channels > 8 || w->block_align != w->channels * (w->bits / 8)) {
                *why = "Unsupported WAV sample format.";
                return false;
            }
            w->decimate = 1;
            while (w->rate / w->decimate > 48000 && w->decimate < 4) {
                w->decimate *= 2;
            }
            if (w->rate < 8000 || w->rate / w->decimate > 48000 || w->rate % w->decimate != 0) {
                *why = "Unsupported WAV sample rate.";
                return false;
            }
            w->out_rate = w->rate / w->decimate;
            w->out_channels = w->channels == 1 ? 1 : 2;
            w->frames = bytes / w->block_align;
            return true;
        }
        pos += 8 + len + (len & 1);  // chunks are word-aligned
    }
    *why = have_fmt ? "The WAV file has no audio data." : "Damaged WAV file.";
    return false;
}

// IEEE single -> s16, integers only.
static int32_t wav_float_to_s16(uint32_t u) {
    uint32_t exp = (u >> 23) & 0xFF;
    if (exp == 0) {
        return 0;  // zero or denormal (far below one LSB)
    }
    int32_t v;
    if (exp >= 127) {  // |x| >= 1.0 (or inf/nan): full scale
        v = 32767;
    } else {
        uint32_t mant = (u & 0x7FFFFF) | 0x800000;  // x = mant * 2^(exp - 150)
        uint32_t shift = 135 - exp;                  // s16 = x * 2^15
        v = shift >= 32 ? 0 : (int32_t) (mant >> shift);
    }
    return (u & 0x80000000u) ? -v : v;
}

static int32_t wav_sample(const wav_info* w, const uint8_t* p) {
    if (w->format == WAV_FLOAT) {
        return wav_float_to_s16(wav_le32(p));
    }
    switch (w->bits) {
    case 8: return ((int32_t) p[0] - 128) << 8;
    case 16: return (int16_t) wav_le16(p);
    case 24: return (int16_t) wav_le16(p + 1);
    default: return (int16_t) wav_le16(p + 2);
    }
}

// Converts output frames [first, first + count) of the file into out
// (out_channels s16 each). Returns how many it wrote.
static uint32_t wav_convert(const wav_info* w, const uint8_t* file, uint32_t first, uint32_t count, int16_t* out) {
    uint32_t total = w->frames / w->decimate;
    if (first >= total) {
        return 0;
    }
    if (count > total - first) {
        count = total - first;
    }
    uint32_t sample_bytes = w->bits / 8;
    for (uint32_t f = 0; f < count; f++) {
        for (uint32_t ch = 0; ch < w->out_channels; ch++) {
            int32_t sum = 0;
            for (uint32_t k = 0; k < w->decimate; k++) {
                const uint8_t* p = file + w->data_offset + ((first + f) * w->decimate + k) * w->block_align
                                   + ch * sample_bytes;
                sum += wav_sample(w, p);
            }
            out[f * w->out_channels + ch] = (int16_t) (sum / (int32_t) w->decimate);
        }
    }
    return count;
}

#pragma GCC visibility pop
