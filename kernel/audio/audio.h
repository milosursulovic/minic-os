#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

// The audio subsystem (Faza II point 26): what sits between programs and
// the sound card driver (kernel/drivers/sound/hda.c).
//
//   applications --(stream handles, syscalls 164-170)--> streams
//   streams --(resample to 48 kHz, per-stream volume)--> mixer
//   mixer --(sum, master volume / mute, clip)--> the card's output ring
//   the card's input ring --> capture ring --> recording handles
//
// A playback stream has its own format (8000..48000 Hz, mono or stereo,
// unsigned 8-bit or signed 16-bit) and a queue the program writes ahead
// into; the mixer runs from the timer interrupt and keeps the card's ring
// MIX_LEAD_BYTES ahead of where the hardware reads. Streams and recording
// handles are kernel objects: closing the handle - or the process
// exiting - releases them.

#define AUDIO_STREAMS 8
#define AUDIO_RECORDERS 4
#define AUDIO_VOLUME_MAX 100

// Called once at boot after the driver.
void audio_init(void);
// Keeps the card's ring fed. From the timer interrupt, and from anything
// that holds interrupts off for long (disk I/O, a CPU spinning for the
// big kernel lock): cheap when the ring is already full enough.
void audio_tick(void);
bool audio_available(void);

// Playback. Returns the stream slot, or -1 (bad format, no free slot, no card).
int audio_stream_open(int owner_process, uint32_t rate, uint32_t channels, uint32_t bits);
void audio_stream_close(int slot);
// Queues up to len bytes of the stream's format; returns how many fit.
uint32_t audio_stream_write(int slot, const uint8_t* data, uint32_t len);
// Bytes still queued (not yet mixed).
uint32_t audio_stream_queued(int slot);
void audio_stream_set_volume(int slot, uint32_t volume);
void audio_stream_set_paused(int slot, bool paused);
// Drops whatever is queued (seeking).
void audio_stream_flush(int slot);

// Recording: 48 kHz 16-bit stereo from the card's input. Returns the
// recorder slot, or -1.
int audio_record_open(void);
void audio_record_close(int slot);
// Copies what was captured since the last read (up to len bytes, whole
// frames); returns the byte count.
uint32_t audio_record_read(int slot, uint8_t* out, uint32_t len);

// The master volume and mute, applied after mixing.
void audio_set_master(uint32_t volume, bool muted);
uint32_t audio_master_volume(void);
bool audio_master_muted(void);

// Peak levels (0..32767) of what was last played and captured - meters.
uint32_t audio_output_peak(void);
uint32_t audio_input_peak(void);
int audio_active_streams(void);

#pragma GCC visibility pop
