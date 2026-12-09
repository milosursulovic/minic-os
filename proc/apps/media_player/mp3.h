// MPEG-1 Layer III (MP3) decoder - hand-written from the Layer III
// specification, in fixed point (ring3 apps build -mgeneral-regs-only: no
// FPU). Every table it uses is in mp3_tables.h.
//
// The pipeline per granule and channel is the spec's own: side info,
// scalefactors (with scfsi reuse), Huffman decoding of big_values pairs
// and count1 quadruples, requantization |is|^(4/3) * 2^(q/4), ms/intensity
// stereo, short-block reordering, alias reduction, IMDCT (36- and 12-point)
// with windowing and overlap-add, frequency inversion, and the polyphase
// synthesis filterbank (matrixing + the 512-tap window D[]).
//
// Number formats: spectral and time-domain values are Q24 in int32
// (1.0 = 1 << 24, the output range being -1.0..1.0); cosine/sine factors
// are Q30; D[] is Q16. PCM out is signed 16-bit.
//
// Not supported: MPEG-2/2.5 (LSF) streams, free-format bitrate.

#pragma once
#include <stdbool.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

#define MP3_FRAME_SAMPLES 1152   // per channel
#define MP3_RESERVOIR_BYTES 2048  // 511 back + one frame's main data (<= 1441)
#define MP3_POW43_MAX 8206       // 15 + 2^13 - 1: the largest escaped value
#define MP3_HUFF_NODES 1500

typedef struct {
    uint32_t sample_rate;
    uint32_t bitrate;  // kbit/s
    uint32_t frame_bytes;
    uint8_t sr_index;  // 0 44.1k, 1 48k, 2 32k (the tables' order)
    uint8_t channels;
    uint8_t mode;      // 0 stereo, 1 joint stereo, 2 dual channel, 3 mono
    uint8_t mode_ext;
    bool crc;
} mp3_header;

typedef struct {
    uint32_t part2_3_length;
    uint32_t big_values;
    int32_t global_gain;
    uint32_t scalefac_compress;
    uint8_t window_switching;
    uint8_t block_type;
    uint8_t mixed;
    uint8_t table_select[3];
    uint8_t subblock_gain[3];
    uint8_t region0_count;
    uint8_t region1_count;
    uint8_t preflag;
    uint8_t scalefac_scale;
    uint8_t count1table;
} mp3_granule;

typedef struct {
    uint8_t reservoir[MP3_RESERVOIR_BYTES];
    uint32_t reservoir_len;
    uint8_t scalefac_l[2][22];
    uint8_t scalefac_s[2][13][3];
    int32_t is[2][576];       // Huffman-decoded values
    int32_t xr[2][576];       // requantized, then the IMDCT's input
    uint32_t nonzero[2];      // lines past this are all zero
    int32_t overlap[2][576];  // the IMDCT's second halves, per subband
    int32_t v[2][1024];       // synthesis FIFO
    uint32_t v_offset[2];
} mp3_decoder;

void mp3_setup(void);
bool mp3_is_lsf_header(const uint8_t* p);
uint32_t mp3_skip_id3(const uint8_t* d, uint32_t size);
bool mp3_find_frame(const uint8_t* d, uint32_t size, uint32_t* pos, mp3_header* h);
bool mp3_is_info_frame(const uint8_t* p, const mp3_header* h);
void mp3_reset(mp3_decoder* d);
bool mp3_decode_frame(mp3_decoder* d, const uint8_t* p, const mp3_header* h, int16_t* out);

#pragma GCC visibility pop
