#include "audio.h"

typedef enum {
    AUDIO_SINK_FILE_WAV,
    AUDIO_SINK_FILE_OPUS,
    AUDIO_SINK_STREAM,
} audio_sink_type_t;
