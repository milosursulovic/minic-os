#include "sound.h"
#include "../../../kernel/audio/audio.h"
#include "../../../kernel/drivers/sound/hda.h"
#include "../../../kernel/drivers/io/io.h"
#include "../../../kernel/lib/strings.h"
#include "../../../kernel/sched/task.h"

// Stream A: 440 Hz, 8 kHz mono. Stream B: 1000 Hz, 11025 Hz stereo, the
// left channel twice as loud as the right. Both one second, played at
// once - the mix must hold both tones, A equally in both channels.
#define A_RATE 8000
#define A_FREQ 440
#define A_AMPLITUDE 8000
#define B_RATE 11025
#define B_FREQ 1000
#define B_LEFT 8000
#define B_RIGHT 4000

static void report(const char* label, uint64_t value) {
    serial_print(label);
    vga_print(label);
    serial_print("0x");
    vga_print("0x");
    print_hex(value);
    new_line();
}

// A triangle wave sample: `i` samples in, at `rate`, `freq` Hz, peak `amplitude`.
static int16_t triangle(uint32_t i, uint32_t rate, uint32_t freq, int32_t amplitude) {
    uint64_t period = (uint64_t) rate * 1000 / freq;  // in thousandths of a sample
    int64_t p = (int64_t) (((uint64_t) i * 1000) % period);
    int64_t quarter = (int64_t) period / 4;
    int64_t v;
    if (p < quarter) {
        v = p * amplitude / quarter;
    } else if (p < 3 * quarter) {
        v = amplitude - (p - quarter) * amplitude / quarter;
    } else {
        v = -amplitude + (p - 3 * quarter) * amplitude / quarter;
    }
    return (int16_t) v;
}

void cmd_soundtest(void) {
    report("sound: card present=", audio_available());
    if (!audio_available()) {
        return;
    }
    report("sound: codec id=", hda_codec_id());
    int a = audio_stream_open(-1, A_RATE, 1, 16);
    int b = audio_stream_open(-1, B_RATE, 2, 16);
    int rec = audio_record_open();
    report("sound: stream A slot=", (uint64_t) (int64_t) a);
    report("sound: stream B slot=", (uint64_t) (int64_t) b);
    report("sound: recorder slot=", (uint64_t) (int64_t) rec);
    if (a < 0 || b < 0) {
        return;
    }
    static int16_t a_samples[A_RATE];
    static int16_t b_samples[B_RATE * 2];
    for (uint32_t i = 0; i < A_RATE; i++) {
        a_samples[i] = triangle(i, A_RATE, A_FREQ, A_AMPLITUDE);
    }
    for (uint32_t i = 0; i < B_RATE; i++) {
        b_samples[i * 2] = triangle(i, B_RATE, B_FREQ, B_LEFT);
        b_samples[i * 2 + 1] = triangle(i, B_RATE, B_FREQ, B_RIGHT);
    }
    // Queued back to back, interrupts off: both start on the same mix.
    uint64_t flags;
    __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(flags) : : "memory");
    uint32_t qa = audio_stream_write(a, (const uint8_t*) a_samples, sizeof(a_samples));
    uint32_t qb = audio_stream_write(b, (const uint8_t*) b_samples, sizeof(b_samples));
    if ((flags & 0x200) != 0) {
        __asm__ volatile("sti" : : : "memory");
    }
    report("sound: A bytes queued=", qa);
    report("sound: B bytes queued=", qb);
    static uint8_t captured[8192];
    uint32_t captured_total = 0;
    uint32_t peak = 0;
    for (int wait = 0; wait < 600 && (audio_stream_queued(a) > 0 || audio_stream_queued(b) > 0); wait++) {
        sleep_ticks(1);
        uint32_t p = audio_output_peak();
        peak = p > peak ? p : peak;
        if (rec >= 0) {
            uint32_t n;
            while ((n = audio_record_read(rec, captured, sizeof(captured))) > 0) {
                captured_total += n;
            }
        }
    }
    report("sound: left in queues=", audio_stream_queued(a) + audio_stream_queued(b));
    report("sound: output peak=", peak);
    report("sound: bytes recorded=", captured_total);
    audio_stream_close(a);
    audio_stream_close(b);
    if (rec >= 0) {
        audio_record_close(rec);
    }
}
