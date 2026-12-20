#ifndef AUDIO_H
#define AUDIO_H

#include <stdbool.h>
#include <stdint.h>

#include "fifo.h"

typedef enum {
    AUDIO_DEV_IN,
    AUDIO_DEV_OUT,
} audio_dev_t;

typedef enum {
    AUDIO_RATE_NONE,
    AUDIO_RATE_8,
    AUDIO_RATE_44_1,
    AUDIO_RATE_48,
} audio_rate_t;

typedef struct audio_sink audio_sink_t;
typedef struct audio_src audio_src_t;

void audio_dev_init();
void audio_dev_process();
void audio_dev_set_rate(const audio_dev_t dev, const audio_rate_t rate);
fifo_t *audio_dev_get_fifo(const audio_dev_t dev);
bool audio_dev_is_half_full(const audio_dev_t dev);

audio_sink_t *audio_sink_create_file_wav(const char *filepath);
audio_sink_t *audio_sink_create_file_opus(const char *filepath);
audio_sink_t *audio_sink_create_stream(const uint8_t ip1,
                                       const uint8_t ip2,
                                       const uint8_t ip3,
                                       const uint8_t ip4,
                                       const uint16_t port);
void audio_sink_destroy(audio_sink_t *sink);
void audio_sink_process(audio_sink_t *sink);

audio_src_t *audio_src_create_file_wav(const char *filepath);
audio_src_t *audio_src_create_file_mp3(const char *filepath);
audio_src_t *audio_src_create_file_opus(const char *filepath);
audio_src_t *audio_src_create_stream();
void audio_src_destroy(audio_src_t *src);
bool audio_src_process(audio_src_t *src);

#endif
