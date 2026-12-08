// Media Player (Faza II): plays MP3 (MPEG-1 Layer III) and WAV files
// through the audio API (gui_toolkit/audio.h). The MP3 decoder (mp3.h)
// and the WAV reader (wav.h) are this app's own, hand-written; an
// untrusted file is parsed here in ring3, never by the kernel.
//
// Opening a file makes its folder's .mp3/.wav files the playlist; the
// next one starts when a track ends. Play/Pause, Stop, Previous/Next,
// seeking (click or drag the progress bar, Left/Right = 5 s) and volume
// (the bar, Up/Down). Other apps open a file here by sending
// "open <path>" to "app.player" (Files does on double-click); the reply
// is "ok" or "err".
//
// Decoding runs on a worker thread that keeps the audio stream's queue
// full (gt_audio_write blocks while it is); the window only posts
// requests to it and reads back where playback is. The worker's stack is
// one 4KB page, so every big buffer here and in the decoder is static.
// The window repaints only what changed, and the progress bar at most a
// few times a second: drawing text goes through the kernel, under the
// big kernel lock, and a busy repaint loop starves the worker (on the
// other CPU) long enough to empty the stream.
//
// _start must be at offset 0 - see ring3prog.c's own comment on this;
// same __attribute__((section(".text.start"))) + ring3.ld requirement.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../gui_toolkit.h"
#include "mp3.h"
#include "wav.h"

#define WINDOW_W 600
#define WINDOW_H 480
#define PATH_MAX_LEN 128
#define NAME_MAX 20  // kernel/fs/vfs/vfs.h's VFS_LIST_NAME_MAX
#define MAX_TRACKS 128
#define MAX_FILE_BYTES (64u * 1024 * 1024)  // one gt_mem_map region
#define WAV_CHUNK 2048                      // frames per write
#define PREFILL_BYTES 196608                // queued before a start or a seek is heard (of 256KB)
#define ROW_H 26
#define NOW_H 84
#define BAR_H 40
#define BAR_X 16
#define STATE_Y 60
#define VOLUME_W 140
#define SEEK_STEP_MS 5000
#define VOLUME_STEP 10

#define BACKGROUND 0xFFFFFFu
#define PANEL 0xF3F6FAu
#define TEXT 0x202020u
#define DIM 0x6B7785u
#define ACCENT 0x3875D7u
#define TRACK 0xD6DCE4u
#define ROW_ALT 0xF7F9FCu
#define PLAYING_TEXT 0x1F5FB8u

#define KIND_NONE 0
#define KIND_MP3 1
#define KIND_WAV 2

#define REQ_NONE 0
#define REQ_OPEN 1
#define REQ_SEEK 2
#define REQ_STOP 3

#define STATE_IDLE 0     // nothing loaded (or it failed)
#define STATE_PLAYING 1
#define STATE_PAUSED 2
#define STATE_STOPPED 3  // loaded, at the start, not playing
#define STATE_ENDED 4    // played to the end (the window moves on)
#define STATE_LOADING 5  // an open is on its way to the worker

static gt_app g_app;
static gt_app_window* g_window;
static gt_widget* g_now;  // title, format, state, volume - redrawn when they change
static gt_widget* g_bar;  // the progress bar and times - redrawn as playback moves
static gt_widget* g_list;
static gt_widget* g_status;
static gt_widget* g_play_button;

// ---- the playlist (window side) ----

static char g_folder[PATH_MAX_LEN];
static char g_tracks[MAX_TRACKS][NAME_MAX];
static int g_track_count;
static int g_current = -1;  // the track loaded/playing
static int g_selected = -1;
static int g_scroll;
static int g_last_click_row = -1;
static uint64_t g_last_click_tick;

// ---- shared with the worker ----

static int g_mutex = -1;
static volatile int g_request;              // REQ_*, under g_mutex
static char g_request_path[PATH_MAX_LEN];   // REQ_OPEN's file
static volatile uint32_t g_request_ms;      // REQ_SEEK's target
static volatile bool g_request_play;        // REQ_OPEN: start playing
static volatile bool g_paused;              // set by the window
static volatile int g_state = STATE_IDLE;   // set by the worker
static volatile int g_stream = -1;
static volatile uint32_t g_volume = 80;
static volatile bool g_info_changed;        // the worker loaded something new
// What's loaded - written by the worker before it raises g_info_changed.
static char g_info_title[NAME_MAX];
static char g_info_line[96];
static char g_error[96];
static volatile uint32_t g_rate;
static volatile uint32_t g_channels;
static volatile uint64_t g_total_frames;    // output frames (per channel)
static volatile uint64_t g_written_frames;  // queued to the stream so far
static bool g_prefill;  // the worker's: fill the paused stream before it plays

// ---- the worker's own ----

static uint8_t* g_file;
static uint64_t g_file_map_bytes;
static uint32_t g_file_size;
static int g_kind = KIND_NONE;
static mp3_decoder g_mp3;
static uint32_t g_mp3_first;  // offset of the first audio frame
static uint32_t g_mp3_pos;    // next frame to decode
static wav_info g_wav;
static uint64_t g_wav_next;   // next output frame
static int16_t g_pcm[MP3_FRAME_SAMPLES * 2];
static int16_t g_wav_pcm[WAV_CHUNK * 2];

// ---- strings ----

static uint32_t length_of(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static void copy_text(char* out, const char* in, uint32_t max) {
    uint32_t i = 0;
    while (i + 1 < max && in[i] != '\0') {
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
}

static void append_text(char* out, uint32_t max, const char* text) {
    uint32_t len = length_of(out);
    while (*text != '\0' && len + 1 < max) {
        out[len++] = *text++;
    }
    out[len] = '\0';
}

static void append_number(char* out, uint32_t max, uint64_t value) {
    char digits[24];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + value % 10);
        value /= 10;
    } while (value != 0);
    char s[24];
    for (int i = 0; i < n; i++) {
        s[i] = digits[n - 1 - i];
    }
    s[n] = '\0';
    append_text(out, max, s);
}

// "m:ss" (or "h:mm:ss").
static void append_time(char* out, uint32_t max, uint64_t seconds) {
    uint64_t h = seconds / 3600;
    uint64_t m = (seconds / 60) % 60;
    uint64_t s = seconds % 60;
    if (h > 0) {
        append_number(out, max, h);
        append_text(out, max, ":");
        if (m < 10) {
            append_text(out, max, "0");
        }
    }
    append_number(out, max, m);
    append_text(out, max, s < 10 ? ":0" : ":");
    append_number(out, max, s);
}

static char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char) (c - 'A' + 'a') : c;
}

static bool has_extension(const char* name, const char* ext) {
    uint32_t n = length_of(name);
    uint32_t e = length_of(ext);
    if (n <= e + 1 || name[n - e - 1] != '.') {
        return false;
    }
    for (uint32_t i = 0; i < e; i++) {
        if (lower(name[n - e + i]) != ext[i]) {
            return false;
        }
    }
    return true;
}

static bool is_audio_name(const char* name) {
    return has_extension(name, "mp3") || has_extension(name, "wav");
}

// Case-insensitive name order.
static int compare_names(const char* a, const char* b) {
    while (*a != '\0' && lower(*a) == lower(*b)) {
        a++;
        b++;
    }
    return (int) (uint8_t) lower(*a) - (int) (uint8_t) lower(*b);
}

static const char* name_of(const char* path) {
    const char* name = path;
    for (const char* c = path; *c != '\0'; c++) {
        if (*c == '/') {
            name = c + 1;
        }
    }
    return name;
}

// ---- the worker: loading ----

static void unload(void) {
    if (g_file != NULL) {
        gt_mem_unmap((uint64_t) g_file, g_file_map_bytes);
        g_file = NULL;
    }
    g_kind = KIND_NONE;
}

static void close_stream(void) {
    if (g_stream >= 0) {
        gt_audio_close(g_stream);
        g_stream = -1;
    }
}

// Counts the MP3's frames (VBR files have no fixed frame size).
static uint64_t mp3_count_frames(void) {
    uint64_t frames = 0;
    uint32_t pos = g_mp3_first;
    mp3_header h;
    while (mp3_find_frame(g_file, g_file_size, &pos, &h) && pos + h.frame_bytes <= g_file_size) {
        frames++;
        pos += h.frame_bytes;
    }
    return frames;
}

static bool load_mp3(const char** why, char* line, uint32_t max) {
    uint32_t pos = mp3_skip_id3(g_file, g_file_size);
    mp3_header h;
    if (!mp3_find_frame(g_file, g_file_size, &pos, &h)) {
        uint32_t p = mp3_skip_id3(g_file, g_file_size);
        *why = (p + 4 <= g_file_size && mp3_is_lsf_header(g_file + p))
                   ? "MPEG-2 (low sample rate) MP3s aren't supported."
                   : "No MPEG-1 Layer III audio found in this file.";
        return false;
    }
    if (mp3_is_info_frame(g_file + pos, &h)) {
        pos += h.frame_bytes;  // the Xing/Info header: no audio in it
    }
    g_mp3_first = pos;
    g_mp3_pos = pos;
    mp3_reset(&g_mp3);
    g_rate = h.sample_rate;
    g_channels = h.channels;
    g_total_frames = mp3_count_frames() * MP3_FRAME_SAMPLES;
    uint64_t seconds = g_total_frames / h.sample_rate;
    uint64_t kbps = seconds > 0 ? (uint64_t) (g_file_size - g_mp3_first) * 8 / 1000 / seconds : h.bitrate;
    copy_text(line, "MP3  ", max);
    append_number(line, max, h.sample_rate);
    append_text(line, max, " Hz  ");
    append_text(line, max, h.channels == 1 ? "mono  " : (h.mode == 1 ? "joint stereo  " : "stereo  "));
    append_number(line, max, kbps);
    append_text(line, max, " kbps");
    return true;
}

static bool load_wav(const char** why, char* line, uint32_t max) {
    if (!wav_parse(g_file, g_file_size, &g_wav, why)) {
        return false;
    }
    g_wav_next = 0;
    g_rate = g_wav.out_rate;
    g_channels = g_wav.out_channels;
    g_total_frames = g_wav.frames / g_wav.decimate;
    copy_text(line, "WAV  ", max);
    append_number(line, max, g_wav.rate);
    append_text(line, max, " Hz  ");
    append_number(line, max, g_wav.bits);
    append_text(line, max, g_wav.format == WAV_FLOAT ? "-bit float  " : "-bit  ");
    if (g_wav.channels <= 2) {
        append_text(line, max, g_wav.channels == 1 ? "mono" : "stereo");
    } else {
        append_number(line, max, g_wav.channels);
        append_text(line, max, " channels (first two played)");
    }
    return true;
}

static bool load(const char* path) {
    close_stream();
    unload();
    g_written_frames = 0;
    g_total_frames = 0;
    const char* why = NULL;
    static char line[96];
    static char p[PATH_MAX_LEN];
    copy_text(p, path, sizeof(p));
    uint32_t size = 0;
    bool is_dir = false;
    if (!gt_vfs_stat(p, &size, &is_dir, NULL, NULL) || is_dir) {
        why = "The file can't be opened.";
    } else if (size == 0 || size > MAX_FILE_BYTES - 1) {
        why = size == 0 ? "The file is empty." : "The file is too large (64 MB at most).";
    } else {
        g_file_map_bytes = (uint64_t) size + 1;
        g_file = (uint8_t*) gt_mem_map(g_file_map_bytes, GT_MEM_READ | GT_MEM_WRITE);
        if (g_file == NULL) {
            why = "Not enough memory for the file.";
        } else if (gt_vfs_read(p, g_file, size + 1) != (int) size) {
            why = "Can't read the file.";
        } else {
            g_file_size = size;
            bool ok;
            if (wav_is_wav(g_file, size)) {
                g_kind = KIND_WAV;
                ok = load_wav(&why, line, sizeof(line));
            } else {
                g_kind = KIND_MP3;
                ok = load_mp3(&why, line, sizeof(line));
            }
            if (ok) {
                g_stream = gt_audio_open(g_rate, g_channels, 16);
                if (g_stream < 0) {
                    why = "No sound card (or every audio stream is busy).";
                } else {
                    gt_audio_set_volume(g_stream, g_volume);
                }
            }
        }
    }
    copy_text(g_info_title, name_of(path), sizeof(g_info_title));
    if (why != NULL) {
        unload();
        close_stream();
        copy_text(g_info_line, "", sizeof(g_info_line));
        copy_text(g_error, why, sizeof(g_error));
        g_state = STATE_IDLE;
        g_info_changed = true;
        return false;
    }
    copy_text(g_info_line, line, sizeof(g_info_line));
    g_error[0] = '\0';
    g_info_changed = true;
    return true;
}

// Repositions to output frame `target` (rounded down to a frame boundary
// for MP3). MP3: decoding restarts two frames earlier, quietly, so the
// bit reservoir and the filterbank's overlap are primed again.
static void seek_to(uint64_t target) {
    if (target > g_total_frames) {
        target = g_total_frames;
    }
    if (g_stream >= 0) {
        gt_audio_flush(g_stream);
    }
    if (g_kind == KIND_WAV) {
        g_wav_next = target;
        g_written_frames = target;
        return;
    }
    if (g_kind != KIND_MP3) {
        return;
    }
    uint64_t index = target / MP3_FRAME_SAMPLES;
    uint64_t prime = index < 2 ? index : 2;
    mp3_reset(&g_mp3);
    uint32_t pos = g_mp3_first;
    mp3_header h;
    uint64_t i = 0;
    while (i + prime < index && mp3_find_frame(g_file, g_file_size, &pos, &h)) {
        pos += h.frame_bytes;
        i++;
    }
    for (uint64_t k = 0; k < prime && mp3_find_frame(g_file, g_file_size, &pos, &h)
                         && pos + h.frame_bytes <= g_file_size; k++) {
        mp3_decode_frame(&g_mp3, g_file + pos, &h, g_pcm);
        pos += h.frame_bytes;
    }
    g_mp3_pos = pos;
    g_written_frames = index * MP3_FRAME_SAMPLES;
}

// Decodes and queues the next piece; false at the end of the file.
static bool play_some(void) {
    if (g_kind == KIND_MP3) {
        mp3_header h;
        uint32_t pos = g_mp3_pos;
        if (!mp3_find_frame(g_file, g_file_size, &pos, &h) || pos + h.frame_bytes > g_file_size) {
            return false;
        }
        mp3_decode_frame(&g_mp3, g_file + pos, &h, g_pcm);
        g_mp3_pos = pos + h.frame_bytes;
        gt_audio_write(g_stream, g_pcm, MP3_FRAME_SAMPLES * h.channels * 2);
        g_written_frames += MP3_FRAME_SAMPLES;
        return true;
    }
    if (g_kind == KIND_WAV) {
        uint32_t n = wav_convert(&g_wav, g_file, (uint32_t) g_wav_next, WAV_CHUNK, g_wav_pcm);
        if (n == 0) {
            return false;
        }
        g_wav_next += n;
        gt_audio_write(g_stream, g_wav_pcm, n * g_wav.out_channels * 2);
        g_written_frames += n;
        return true;
    }
    return false;
}

static void worker_entry(void) {
    static char path[PATH_MAX_LEN];
    for (;;) {
        gt_mutex_lock(g_mutex);
        int req = g_request;
        g_request = REQ_NONE;
        bool start = g_request_play;
        uint32_t ms = g_request_ms;
        if (req == REQ_OPEN) {
            copy_text(path, g_request_path, sizeof(path));
        }
        gt_mutex_unlock(g_mutex);

        if (req == REQ_OPEN) {
            if (load(path)) {
                g_state = start ? STATE_PLAYING : STATE_STOPPED;
                g_prefill = true;
            }
        } else if (req == REQ_SEEK && g_kind != KIND_NONE) {
            seek_to((uint64_t) ms * g_rate / 1000);
            g_prefill = true;
            if (g_state == STATE_ENDED) {
                g_state = STATE_PAUSED;
            }
        } else if (req == REQ_STOP && g_kind != KIND_NONE) {
            seek_to(0);
            g_state = STATE_STOPPED;
        }

        // A start or a seek first fills the (paused) stream, so a hiccup
        // right then - the window repainting, another app busy - can't
        // empty it.
        // (A new stream starts out playing, so pause it first.)
        if (g_prefill && g_kind != KIND_NONE && g_state != STATE_IDLE) {
            gt_audio_pause(g_stream, true);
            while (gt_audio_queued(g_stream) < PREFILL_BYTES && play_some()) {
            }
            g_prefill = false;
        }
        if (g_stream >= 0) {
            gt_audio_pause(g_stream, g_paused || g_state != STATE_PLAYING);
        }
        if (g_state == STATE_PLAYING && !g_paused) {
            if (!play_some()) {
                gt_audio_drain(g_stream);  // let the last of it play out
                gt_mutex_lock(g_mutex);
                if (g_request == REQ_NONE) {  // (not if the window already asked for more)
                    g_state = STATE_ENDED;
                }
                gt_mutex_unlock(g_mutex);
            }
        } else {
            gt_sleep_ticks(2);
        }
    }
}

// ---- the window side: requests ----

static void post_open(const char* path, bool play) {
    gt_mutex_lock(g_mutex);
    copy_text(g_request_path, path, sizeof(g_request_path));
    g_request_play = play;
    g_request = REQ_OPEN;
    g_state = STATE_LOADING;  // until the worker has it open: the end of the last track is over
    gt_mutex_unlock(g_mutex);
}

static void post(int req, uint32_t ms) {
    gt_mutex_lock(g_mutex);
    g_request_ms = ms;
    g_request = req;
    gt_mutex_unlock(g_mutex);
}

// Where playback is, in output frames: what's been queued minus what's
// still waiting in the stream.
static uint64_t played_frames(void) {
    uint64_t written = g_written_frames;
    int s = g_stream;
    uint32_t frame_bytes = g_channels * 2;
    uint64_t queued = (s >= 0 && frame_bytes != 0) ? gt_audio_queued(s) / frame_bytes : 0;
    return written > queued ? written - queued : 0;
}

static void build_track_path(char* out, int i) {
    copy_text(out, g_folder, PATH_MAX_LEN);
    if (length_of(out) > 1) {
        append_text(out, PATH_MAX_LEN, "/");
    }
    append_text(out, PATH_MAX_LEN, g_tracks[i]);
}

static void play_track(int i) {
    if (i < 0 || i >= g_track_count) {
        return;
    }
    g_current = i;
    g_selected = i;
    g_paused = false;
    char path[PATH_MAX_LEN];
    build_track_path(path, i);
    post_open(path, true);
    char s[80];
    copy_text(s, "Opening ", sizeof(s));
    append_text(s, sizeof(s), g_tracks[i]);
    append_text(s, sizeof(s), "...");
    gt_widget_set_text(g_status, s);
    gt_widget_redraw(g_list);
}

// The folder's playable files, sorted, become the playlist.
static void load_folder(const char* path) {
    uint32_t n = length_of(path);
    uint32_t slash = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (path[i] == '/') {
            slash = i;
        }
    }
    copy_text(g_folder, path, slash == 0 ? 2 : slash + 1);
    g_track_count = 0;
    char name[NAME_MAX];
    uint32_t size;
    bool is_dir;
    for (int i = 0; g_track_count < MAX_TRACKS && gt_fs_list(g_folder, i, name, &size, &is_dir); i++) {
        if (is_dir || !is_audio_name(name)) {
            continue;
        }
        int at = g_track_count;
        while (at > 0 && compare_names(name, g_tracks[at - 1]) < 0) {
            copy_text(g_tracks[at], g_tracks[at - 1], NAME_MAX);
            at--;
        }
        copy_text(g_tracks[at], name, NAME_MAX);
        g_track_count++;
    }
    g_scroll = 0;
}

// Opens path and plays it, with its folder as the playlist.
static bool open_file(const char* path) {
    if (!is_audio_name(path)) {
        gt_widget_set_text(g_status, "Only .mp3 and .wav files play here.");
        return false;
    }
    load_folder(path);
    const char* name = name_of(path);
    int index = -1;
    for (int i = 0; i < g_track_count; i++) {
        if (compare_names(g_tracks[i], name) == 0) {
            index = i;
        }
    }
    if (index < 0) {
        gt_widget_set_text(g_status, "That file isn't there.");
        gt_widget_redraw(g_list);
        return false;
    }
    play_track(index);
    return true;
}

// ---- drawing ----

static void draw_bar(int id, int32_t x, int32_t y, uint32_t w, uint32_t h, uint64_t value, uint64_t max) {
    gt_fill(id, gt_make_rect(x, y, w, h), TRACK);
    uint32_t filled = max > 0 ? (uint32_t) (value * w / max) : 0;
    filled = filled > w ? w : filled;
    gt_fill(id, gt_make_rect(x, y, filled, h), ACCENT);
    int32_t knob = x + (int32_t) filled - 5;
    gt_fill(id, gt_make_rect(knob < x ? x : knob, y - 3, 10, h + 6), ACCENT);
}

static void now_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    gt_batch_begin(id);
    gt_fill(id, r, PANEL);
    int state = g_state;
    const char* title = g_info_title[0] != '\0' ? g_info_title : "Nothing playing";
    gt_window_draw_text_ttf(id, r.x + BAR_X, r.y + 10, 18, TEXT, title);
    const char* sub = g_error[0] != '\0' ? g_error : (g_info_line[0] != '\0' ? g_info_line : "Open an MP3 or WAV file.");
    gt_window_draw_text_ttf(id, r.x + BAR_X, r.y + 36, 12, g_error[0] != '\0' ? 0xC62828u : DIM, sub);
    const char* state_text = state == STATE_PLAYING ? (g_paused ? "Paused" : "Playing")
                             : state == STATE_PAUSED ? "Paused"
                             : state == STATE_STOPPED ? "Stopped"
                             : state == STATE_ENDED ? "Finished"
                             : state == STATE_LOADING ? "Loading..." : "";
    gt_window_draw_text_ttf(id, r.x + BAR_X, r.y + STATE_Y, 13, TEXT, state_text);
    char vol[24];
    copy_text(vol, "Volume ", sizeof(vol));
    append_number(vol, sizeof(vol), g_volume);
    append_text(vol, sizeof(vol), "%");
    int32_t vx = r.x + (int32_t) r.width - BAR_X - VOLUME_W;
    uint32_t tw = 0;
    uint32_t th = 0;
    gt_text_measure(12, vol, &tw, &th);
    gt_window_draw_text_ttf(id, vx - (int32_t) tw - 10, r.y + STATE_Y, 12, DIM, vol);
    draw_bar(id, vx, r.y + STATE_Y + 5, VOLUME_W, 6, g_volume, GT_AUDIO_VOLUME_MAX);
    gt_batch_end(id);
}

// What the progress bar last showed (to skip repaints that change nothing).
static uint32_t g_bar_pixel = 0xFFFFFFFFu;
static uint64_t g_bar_seconds = ~0ull;
static uint64_t g_bar_total = ~0ull;

static uint64_t shown_position(void) {
    uint64_t total = g_total_frames;
    uint64_t pos = g_state == STATE_IDLE ? 0 : played_frames();
    return pos > total ? total : pos;
}

static void bar_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    gt_batch_begin(id);
    gt_fill(id, r, PANEL);
    uint32_t bar_w = r.width - 2 * BAR_X;
    uint64_t total = g_total_frames;
    uint64_t pos = shown_position();
    uint32_t rate = g_rate;
    draw_bar(id, r.x + BAR_X, r.y + 6, bar_w, 6, pos, total);
    char t[32];
    t[0] = '\0';
    append_time(t, sizeof(t), rate ? pos / rate : 0);
    gt_window_draw_text_ttf(id, r.x + BAR_X, r.y + 18, 12, DIM, t);
    t[0] = '\0';
    append_time(t, sizeof(t), rate ? total / rate : 0);
    uint32_t tw = 0;
    uint32_t th = 0;
    gt_text_measure(12, t, &tw, &th);
    gt_window_draw_text_ttf(id, r.x + (int32_t) (r.width - BAR_X - tw), r.y + 18, 12, DIM, t);
    g_bar_pixel = total > 0 ? (uint32_t) (pos * bar_w / total) : 0;
    g_bar_seconds = rate ? pos / rate : 0;
    g_bar_total = total;
    gt_batch_end(id);
}

static int visible_rows(void) {
    int rows = (int) g_list->r.height / ROW_H;
    return rows < 1 ? 1 : rows;
}

static void list_draw(gt_widget* w, void* ctx) {
    (void) ctx;
    int id = w->window->id;
    gt_rect r = w->r;
    gt_batch_begin(id);
    gt_fill(id, r, BACKGROUND);
    int rows = visible_rows();
    for (int row = 0; row < rows && g_scroll + row < g_track_count; row++) {
        int i = g_scroll + row;
        gt_rect rr = gt_make_rect(r.x, r.y + row * ROW_H, r.width, ROW_H);
        bool selected = i == g_selected;
        gt_fill(id, rr, selected ? ACCENT : ((i & 1) ? ROW_ALT : BACKGROUND));
        uint32_t fg = selected ? 0xFFFFFFu : (i == g_current ? PLAYING_TEXT : TEXT);
        gt_icon_draw(id, rr.x + 8, rr.y + 3, GT_ICON_AUDIO, 20);
        char label[NAME_MAX + 4];
        copy_text(label, g_tracks[i], sizeof(label));
        gt_window_draw_text_ttf(id, rr.x + 36, rr.y + 6, 13, fg, label);
        if (i == g_current) {
            gt_window_draw_text_ttf(id, rr.x + (int32_t) rr.width - 90, rr.y + 6, 12, selected ? 0xFFFFFFu : PLAYING_TEXT,
                                    g_state == STATE_PLAYING && !g_paused ? "now playing" : "current");
        }
    }
    if (g_track_count == 0) {
        gt_text_in_box(id, r.x + 16, r.y + 12, 24, DIM, "The playlist is the opened file's folder.");
    }
    gt_batch_end(id);
}

// ---- controls ----

static void update_play_button(void) {
    bool playing = g_state == STATE_PLAYING && !g_paused;
    gt_widget_set_text(g_play_button, playing ? "Pause" : "Play");
}

static void toggle_play(void) {
    int state = g_state;
    if (state == STATE_IDLE || g_current < 0) {
        if (g_track_count > 0) {
            play_track(g_selected >= 0 ? g_selected : 0);
        }
        return;
    }
    if (state == STATE_ENDED) {
        play_track(g_current);
        return;
    }
    if (state == STATE_STOPPED || state == STATE_PAUSED) {
        g_paused = false;
        g_state = STATE_PLAYING;
    } else {
        g_paused = !g_paused;
    }
    update_play_button();
    gt_widget_redraw(g_now);
    gt_widget_redraw(g_list);
}

static void seek_ms(int64_t ms) {
    if (g_state == STATE_IDLE || g_rate == 0) {
        return;
    }
    int64_t total_ms = (int64_t) (g_total_frames * 1000 / g_rate);
    ms = ms < 0 ? 0 : (ms > total_ms ? total_ms : ms);
    post(REQ_SEEK, (uint32_t) ms);
    g_bar_pixel = 0xFFFFFFFFu;  // the next tick repaints it
}

static void set_volume(int32_t v) {
    v = v < 0 ? 0 : (v > GT_AUDIO_VOLUME_MAX ? GT_AUDIO_VOLUME_MAX : v);
    g_volume = (uint32_t) v;
    int s = g_stream;
    if (s >= 0) {
        gt_audio_set_volume(s, g_volume);
    }
    gt_widget_redraw(g_now);
}

static void on_open(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    char dir[PATH_MAX_LEN];
    copy_text(dir, g_folder[0] != '\0' ? g_folder : "/", sizeof(dir));
    char chosen[PATH_MAX_LEN];
    bool picked = gt_file_dialog(false, dir, chosen, sizeof(chosen));
    gt_window_activate(g_window->id, true);
    if (picked) {
        open_file(chosen);
    }
}

static void on_play(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    toggle_play();
}

static void on_stop(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    if (g_state != STATE_IDLE) {
        g_paused = false;
        post(REQ_STOP, 0);
    }
}

static void on_previous(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    // Like most players: back to the start first, then the previous track.
    if (g_current >= 0 && g_rate != 0 && played_frames() > 3 * (uint64_t) g_rate) {
        seek_ms(0);
    } else if (g_current > 0) {
        play_track(g_current - 1);
    }
}

static void on_next(gt_widget* w, void* ctx) {
    (void) w;
    (void) ctx;
    if (g_current + 1 < g_track_count) {
        play_track(g_current + 1);
    }
}

// ---- input ----

static void bar_point(gt_widget* w, int32_t x) {
    int32_t bar_w = (int32_t) w->r.width - 2 * BAR_X;
    if (g_rate == 0 || bar_w <= 0) {
        return;
    }
    int32_t dx = x - BAR_X;
    dx = dx < 0 ? 0 : (dx > bar_w ? bar_w : dx);
    uint64_t total_ms = g_total_frames * 1000 / g_rate;
    seek_ms((int64_t) (total_ms * (uint64_t) dx / (uint64_t) bar_w));
}

static void bar_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) y;
    (void) buttons;
    (void) ctx;
    bar_point(w, x);
}

static void bar_drag(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) y;
    (void) buttons;
    (void) ctx;
    bar_point(w, x);
}

static bool g_dragging_volume;

static void now_point(gt_widget* w, int32_t x, int32_t y, bool press) {
    int32_t vx = (int32_t) w->r.width - BAR_X - VOLUME_W;
    if (press) {
        g_dragging_volume = y >= STATE_Y - 6 && x >= vx - 4;
    }
    if (g_dragging_volume) {
        set_volume((x - vx) * GT_AUDIO_VOLUME_MAX / VOLUME_W);
    }
}

static void now_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) buttons;
    (void) ctx;
    now_point(w, x, y, true);
}

static void now_drag(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) buttons;
    (void) ctx;
    now_point(w, x, y, false);
}

static void list_press(gt_widget* w, int32_t x, int32_t y, uint8_t buttons, void* ctx) {
    (void) x;
    (void) buttons;
    (void) ctx;
    int i = g_scroll + y / ROW_H;
    if (i >= g_track_count) {
        g_selected = -1;
        gt_widget_redraw(w);
        return;
    }
    uint64_t now = gt_get_ticks();
    bool double_click = i == g_last_click_row && now - g_last_click_tick < 50;
    g_last_click_row = i;
    g_last_click_tick = now;
    g_selected = i;
    if (double_click) {
        g_last_click_row = -1;
        play_track(i);
    }
    gt_widget_redraw(w);
}

static void select_row(int i) {
    if (g_track_count == 0) {
        return;
    }
    i = i < 0 ? 0 : (i >= g_track_count ? g_track_count - 1 : i);
    g_selected = i;
    if (i < g_scroll) {
        g_scroll = i;
    } else if (i >= g_scroll + visible_rows()) {
        g_scroll = i - visible_rows() + 1;
    }
    gt_widget_redraw(g_list);
}

static void key_event(const gt_input_event_t* evt) {
    if (evt->type == GT_INPUT_EVENT_MOUSE_WHEEL) {
        g_scroll -= evt->wheel_delta;
        int max_scroll = g_track_count - visible_rows();
        g_scroll = g_scroll > max_scroll ? max_scroll : g_scroll;
        g_scroll = g_scroll < 0 ? 0 : g_scroll;
        gt_widget_redraw(g_list);
        return;
    }
    if (evt->type != GT_INPUT_EVENT_KEY_DOWN) {
        return;
    }
    if ((evt->modifiers & GT_INPUT_MODIFIER_EXTENDED) != 0) {
        uint64_t rate = g_rate;
        int64_t at = rate ? (int64_t) (played_frames() * 1000 / rate) : 0;
        if (evt->scancode == GT_KEY_LEFT) {
            seek_ms(at - SEEK_STEP_MS);
        } else if (evt->scancode == GT_KEY_RIGHT) {
            seek_ms(at + SEEK_STEP_MS);
        } else if (evt->scancode == GT_KEY_UP) {
            if (evt->modifiers & GT_INPUT_MODIFIER_CTRL) {
                set_volume((int32_t) g_volume + VOLUME_STEP);
            } else {
                select_row(g_selected - 1);
            }
        } else if (evt->scancode == GT_KEY_DOWN) {
            if (evt->modifiers & GT_INPUT_MODIFIER_CTRL) {
                set_volume((int32_t) g_volume - VOLUME_STEP);
            } else {
                select_row(g_selected + 1);
            }
        }
        return;
    }
    char c = evt->ascii;
    if (c == ' ') {
        toggle_play();
    } else if (c == '\n' || c == '\r') {
        play_track(g_selected);
    } else if (c == '+' || c == '=') {
        set_volume((int32_t) g_volume + VOLUME_STEP);
    } else if (c == '-') {
        set_volume((int32_t) g_volume - VOLUME_STEP);
    }
}

static void list_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) w;
    (void) ctx;
    key_event(evt);
}

static void now_event(gt_widget* w, const gt_input_event_t* evt, void* ctx) {
    (void) w;
    (void) ctx;
    key_event(evt);
}

// ---- the window's clock ----

static int g_shown_state = -1;
static bool g_shown_paused;
static uint64_t g_bar_drawn_at;

static void on_timer(gt_app* app, void* ctx) {
    (void) app;
    (void) ctx;
    if (g_info_changed) {
        g_info_changed = false;
        gt_widget_set_text(g_status, g_error[0] != '\0' ? g_error : g_info_line);
        gt_widget_redraw(g_now);
    }
    int state = g_state;
    if (state == STATE_ENDED && g_request == REQ_NONE) {
        if (g_current + 1 < g_track_count) {
            play_track(g_current + 1);
        } else {
            g_state = STATE_STOPPED;  // the end of the playlist
            post(REQ_STOP, 0);
        }
    }
    if (state != g_shown_state || g_paused != g_shown_paused) {
        g_shown_state = state;
        g_shown_paused = g_paused;
        update_play_button();
        gt_widget_redraw(g_list);
        gt_widget_redraw(g_now);
    }
    // The progress bar: only when what it shows changed, 4 times a second
    // at most.
    uint64_t now = gt_get_ticks();
    uint64_t pos = shown_position();
    uint32_t rate = g_rate;
    uint64_t total = g_total_frames;
    uint32_t bar_w = g_bar->r.width - 2 * BAR_X;
    uint32_t pixel = total > 0 ? (uint32_t) (pos * bar_w / total) : 0;
    uint64_t seconds = rate ? pos / rate : 0;
    if ((pixel != g_bar_pixel || seconds != g_bar_seconds || total != g_bar_total) && now - g_bar_drawn_at >= 25) {
        g_bar_drawn_at = now;
        gt_widget_redraw(g_bar);
    }
}

static void on_message(gt_app* app, const uint8_t* msg, uint32_t len, int sender_process, uint8_t* reply,
                       uint32_t* reply_len) {
    (void) app;
    (void) sender_process;
    bool ok = false;
    if (len > 5 && msg[0] == 'o' && msg[1] == 'p' && msg[2] == 'e' && msg[3] == 'n' && msg[4] == ' ') {
        char path[PATH_MAX_LEN];
        uint32_t n = len - 5 < PATH_MAX_LEN - 1 ? len - 5 : PATH_MAX_LEN - 1;
        for (uint32_t i = 0; i < n; i++) {
            path[i] = (char) msg[5 + i];
        }
        path[n] = '\0';
        ok = open_file(path);
        gt_window_activate(g_window->id, true);
    }
    const char* answer = ok ? "ok" : "err";
    uint32_t n = length_of(answer);
    n = n > *reply_len ? *reply_len : n;
    for (uint32_t i = 0; i < n; i++) {
        reply[i] = (uint8_t) answer[i];
    }
    *reply_len = n;
}

__attribute__((section(".text.start")))
void _start(void) {
    gt_app_init(&g_app, "player");
    gt_app_on_message(&g_app, on_message);
    g_window = gt_app_window_create(&g_app, "Media Player", WINDOW_W, WINDOW_H);
    if (g_window == NULL) {
        gt_syscall(12, 0, 0, 0);
    }
    gt_app_window_set_icon(g_window, GT_ICON_PLAYER);
    gt_audio_apply_saved_master();
    g_mutex = gt_mutex_create();
    mp3_setup();  // the Huffman trees and the x^(4/3) table, once
    gt_widget* root = gt_app_window_root(g_window);
    gt_widget* toolbar = gt_row(root);
    gt_button(toolbar, "Open", on_open, NULL);
    gt_widget* gap = gt_label(toolbar, "");
    gt_widget_stretch(gap);
    gt_button(toolbar, "Previous", on_previous, NULL);
    g_play_button = gt_button(toolbar, "Play", on_play, NULL);
    gt_button(toolbar, "Stop", on_stop, NULL);
    gt_button(toolbar, "Next", on_next, NULL);
    g_now = gt_canvas(root, now_draw, now_event, now_press, now_drag, NULL);
    gt_widget_set_height(g_now, NOW_H);
    g_bar = gt_canvas(root, bar_draw, now_event, bar_press, bar_drag, NULL);
    gt_widget_set_height(g_bar, BAR_H);
    g_list = gt_canvas(root, list_draw, list_event, list_press, NULL, NULL);
    g_status = gt_label(root, "Open an MP3 or WAV file - its folder becomes the playlist.");
    gt_app_window_show(g_window);
    if (g_mutex < 0 || gt_thread_create((uint64_t) &worker_entry) < 0) {
        gt_widget_set_text(g_status, "The player couldn't start its worker.");
    }
    gt_app_add_timer(&g_app, 10, on_timer, NULL);
    gt_app_run(&g_app);
    gt_syscall(12, 0, 0, 0);  // process_exit - never returns
    for (;;) {
    }
}
