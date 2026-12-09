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

bool wav_is_wav(const uint8_t* d, uint32_t size);
bool wav_parse(const uint8_t* d, uint32_t size, wav_info* w, const char** why);
uint32_t wav_convert(const wav_info* w, const uint8_t* file, uint32_t first, uint32_t count, int16_t* out);

#pragma GCC visibility pop
