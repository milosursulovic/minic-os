#include "audio.h"
#include "../user_ptr.h"
#include "../../sched/task.h"
#include "../../audio/audio.h"
#include "../../drivers/sound/hda.h"
#include "../../../proc/ipc/object/object.h"
#include "../../../proc/process.h"

#define AUDIO_CTL_VOLUME 0
#define AUDIO_CTL_PAUSE 1
#define AUDIO_CTL_FLUSH 2
#define AUDIO_CTL_QUEUED 3

typedef struct __attribute__((packed)) {
    uint8_t present;
    uint8_t has_input;
    uint8_t muted;
    uint8_t active_streams;
    uint32_t master_volume;
    uint32_t codec_id;
    uint32_t output_peak;
    uint32_t input_peak;
    char output_name[24];
    char input_name[24];
} audio_info_out;

static void copy_name(char* out, const char* in) {
    int i = 0;
    while (i < 23 && in[i] != '\0') {
        out[i] = in[i];
        i++;
    }
    out[i] = '\0';
}

// A new object + handle for `slot` of `type`, or -1 (the slot released).
static uint64_t new_handle(int caller, int type, int slot) {
    int obj = alloc_object(type, slot);
    if (obj < 0) {
        if (type == OBJ_AUDIO_STREAM) {
            audio_stream_close(slot);
        } else {
            audio_record_close(slot);
        }
        return (uint64_t) -1;
    }
    int handle = alloc_handle(caller, obj, RIGHT_READ | RIGHT_WRITE);
    if (handle < 0) {
        free_object(obj);  // closes the slot too
        return (uint64_t) -1;
    }
    return (uint64_t) handle;
}

// The slot behind the caller's handle if it's an object of `type`, else -1.
static int resolve(int caller, uint64_t handle, int type) {
    if (caller < 0 || handle >= HANDLES_PER_PROCESS || !g_handle_tables[caller][handle].used) {
        return -1;
    }
    int obj = g_handle_tables[caller][handle].object_index;
    return g_objects[obj].type == type ? g_objects[obj].data_index : -1;
}

bool syscall_audio(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t* result) {
    if (num < 164 || num > 169) {
        return false;
    }
    int caller = g_tasks[g_current_task].process_index;
    *result = (uint64_t) -1;
    if (caller < 0) {
        return true;
    }
    if (num == 164) {
        // audio_open(rate, channels | bits << 8) -> stream handle
        int slot = audio_stream_open(caller, (uint32_t) a1, (uint32_t) (a2 & 0xFF), (uint32_t) ((a2 >> 8) & 0xFF));
        if (slot >= 0) {
            *result = new_handle(caller, OBJ_AUDIO_STREAM, slot);
        }
    } else if (num == 165) {
        // audio_transfer(handle, buf, len): a stream queues from buf, a
        // recorder fills buf. Returns the byte count.
        if (!user_ptr(a2)) {
            return true;
        }
        int stream = resolve(caller, a1, OBJ_AUDIO_STREAM);
        int recorder = resolve(caller, a1, OBJ_AUDIO_RECORDER);
        if (stream >= 0) {
            *result = audio_stream_write(stream, (const uint8_t*) a2, (uint32_t) a3);
        } else if (recorder >= 0) {
            *result = audio_record_read(recorder, (uint8_t*) a2, (uint32_t) a3);
        }
    } else if (num == 166) {
        // audio_control(handle, op, value)
        int stream = resolve(caller, a1, OBJ_AUDIO_STREAM);
        if (stream < 0) {
            return true;
        }
        if (a2 == AUDIO_CTL_VOLUME) {
            audio_stream_set_volume(stream, (uint32_t) a3);
            *result = 0;
        } else if (a2 == AUDIO_CTL_PAUSE) {
            audio_stream_set_paused(stream, a3 != 0);
            *result = 0;
        } else if (a2 == AUDIO_CTL_FLUSH) {
            audio_stream_flush(stream);
            *result = 0;
        } else if (a2 == AUDIO_CTL_QUEUED) {
            *result = audio_stream_queued(stream);
        }
    } else if (num == 167) {
        // audio_info(out)
        audio_info_out* out = (audio_info_out*) a1;
        if (!user_ptr(a1)) {
            return true;
        }
        out->present = audio_available();
        out->has_input = audio_available() && hda_has_input();
        out->muted = audio_master_muted();
        out->active_streams = (uint8_t) audio_active_streams();
        out->master_volume = audio_master_volume();
        out->codec_id = hda_codec_id();
        out->output_peak = audio_output_peak();
        out->input_peak = audio_input_peak();
        copy_name(out->output_name, audio_available() ? hda_output_name() : "None");
        copy_name(out->input_name, audio_available() && hda_has_input() ? hda_input_name() : "None");
        *result = 0;
    } else if (num == 168) {
        // audio_set_master(volume, muted): a system setting - root only,
        // and the sandbox denies it.
        if (g_processes[caller].uid != 0) {
            return true;
        }
        audio_set_master((uint32_t) a1, a2 != 0);
        *result = 0;
    } else if (num == 169) {
        // audio_record_open() -> recorder handle. The sandbox denies it:
        // the microphone is private to the user.
        int slot = audio_record_open();
        if (slot >= 0) {
            *result = new_handle(caller, OBJ_AUDIO_RECORDER, slot);
        }
    }
    return true;
}
