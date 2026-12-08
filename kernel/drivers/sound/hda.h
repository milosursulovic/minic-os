#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// Intel High Definition Audio (Faza II point 26): the controller (PCI
// class 04/03 - QEMU's intel-hda, VirtualBox's "Intel HD Audio", real
// chipsets) and its first codec, driven from the public HDA
// specification (rev 1.0a): controller reset, the CORB/RIRB command
// rings, a walk of the codec's widget graph for a DAC -> output pin path
// and a mic/line-in pin -> ADC path, and one cyclic DMA stream each way.
//
// Fixed format both ways: 48 kHz, 16-bit signed, stereo (4 bytes a
// frame). kernel/audio/audio.c (the mixer) keeps the output ring ahead
// of the hardware's read position and drains the input ring.

#define HDA_RATE 48000
#define HDA_FRAME_BYTES 4
#define HDA_RING_BYTES 65536  // per direction: ~341 ms

// Finds and starts the controller. False (and nothing running) without one.
bool hda_init(void);
bool hda_present(void);
bool hda_has_input(void);

// The output ring (HDA_RING_BYTES, written by the mixer) and the byte
// the hardware reads next.
int16_t* hda_out_ring(void);
uint32_t hda_out_position(void);

// The input ring and the byte the hardware writes next; NULL/0 without a
// capture path.
const int16_t* hda_in_ring(void);
uint32_t hda_in_position(void);

// "Realtek ALC887 (10EC:0887)"-style codec vendor/device id, and the
// kinds of pin the paths use (e.g. "Speaker", "Line out", "Microphone").
uint32_t hda_codec_id(void);
const char* hda_output_name(void);
const char* hda_input_name(void);

#pragma GCC visibility pop
