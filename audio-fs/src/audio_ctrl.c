#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>

#include "audio.h"

static audio_proc_t *src = NULL;
static audio_proc_t *sink = NULL;
static audio_ctrl_state_t src_mode = AUDIO_CTRL_STATE_IDLE;
static audio_ctrl_state_t sink_mode = AUDIO_CTRL_STATE_IDLE;

static const char *extension(const char *path) {
    const char *dot = strrchr(path, '.');
    return (dot == NULL) ? "" : dot + 1;
}

bool audio_ctrl_play_start(const char *path) {
    if((path == NULL) || (path[0] == '\0')) {
        return false;
    }

    audio_ctrl_play_stop();

    const char *ext = extension(path);
    if(strcasecmp(ext, "wav") == 0) {
        src = audio_proc_create_src_file_wav(path);
    } else if(strcasecmp(ext, "mp3") == 0) {
        src = audio_proc_create_src_file_mp3(path);
    } else if(strcasecmp(ext, "opus") == 0) {
        src = audio_proc_create_src_file_opus(path);
    }

    src_mode = (src != NULL) ? AUDIO_CTRL_STATE_FILE : AUDIO_CTRL_STATE_IDLE;
    return (src != NULL);
}

bool audio_ctrl_play_stream_start() {
    audio_ctrl_play_stop();
    src = audio_proc_create_src_stream();
    src_mode = (src != NULL) ? AUDIO_CTRL_STATE_RTP : AUDIO_CTRL_STATE_IDLE;
    return src != NULL;
}

void audio_ctrl_play_stop() {
    if(src != NULL) {
        audio_proc_destroy(src);
        src = NULL;
    }
    src_mode = AUDIO_CTRL_STATE_IDLE;
}

bool audio_ctrl_record_start(const char *format, const char *path) {
    if((format == NULL) || (path == NULL) || (path[0] == '\0')) {
        return false;
    }

    audio_ctrl_record_stop();

    if(strcasecmp(format, "wav") == 0) {
        sink = audio_proc_create_sink_file_wav(path);
    } else if(strcasecmp(format, "opus") == 0) {
        sink = audio_proc_create_sink_file_opus(path);
    }

    sink_mode = (sink != NULL) ? AUDIO_CTRL_STATE_FILE : AUDIO_CTRL_STATE_IDLE;
    return (sink != NULL);
}

bool audio_ctrl_record_stream_start(const uint8_t ip1,
                                    const uint8_t ip2,
                                    const uint8_t ip3,
                                    const uint8_t ip4,
                                    const uint16_t port) {
    audio_ctrl_record_stop();
    sink = audio_proc_create_sink_stream(ip1, ip2, ip3, ip4, port);
    sink_mode = (sink != NULL) ? AUDIO_CTRL_STATE_RTP : AUDIO_CTRL_STATE_IDLE;
    return sink != NULL;
}

void audio_ctrl_record_stop() {
    if(sink != NULL) {
        audio_proc_destroy(sink);
        sink = NULL;
    }
    sink_mode = AUDIO_CTRL_STATE_IDLE;
}

audio_ctrl_state_t audio_ctrl_play_state() {
    return src_mode;
}

audio_ctrl_state_t audio_ctrl_record_state() {
    return sink_mode;
}

void audio_ctrl_process() {
    if(src != NULL) {
        if(audio_proc_process(src)) {
            audio_proc_destroy(src);
            src = NULL;
            src_mode = AUDIO_CTRL_STATE_IDLE;
        }
    }

    if(sink != NULL) {
        if(audio_proc_process(sink)) {
            audio_proc_destroy(sink);
            sink = NULL;
            sink_mode = AUDIO_CTRL_STATE_IDLE;
        }
    }
}
