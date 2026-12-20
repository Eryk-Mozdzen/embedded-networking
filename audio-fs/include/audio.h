#ifndef AUDIO_H
#define AUDIO_H

#include <stdbool.h>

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

typedef bool (*audio_proc_process_t)(void *);
typedef void (*audio_proc_destroy_t)(void *);

typedef struct audio_proc audio_proc_t;

void audio_dev_init();
void audio_dev_process();
void audio_dev_set_rate(const audio_dev_t dev, const audio_rate_t rate);
fifo_t *audio_dev_get_fifo(const audio_dev_t dev);
bool audio_dev_is_half_full(const audio_dev_t dev);

audio_proc_t *audio_proc_create(const audio_proc_process_t process,
                                const audio_proc_destroy_t destroy,
                                void *data);
void audio_proc_destroy(audio_proc_t *proc);
bool audio_proc_process(audio_proc_t *proc);

audio_proc_t *audio_proc_create_sink_file_wav(const char *filepath);
audio_proc_t *audio_proc_create_sink_file_opus(const char *filepath);
audio_proc_t *audio_proc_create_sink_stream(const uint8_t ip1,
                                            const uint8_t ip2,
                                            const uint8_t ip3,
                                            const uint8_t ip4,
                                            const uint16_t port);
audio_proc_t *audio_proc_create_src_file_wav(const char *filepath);
audio_proc_t *audio_proc_create_src_file_mp3(const char *filepath);
audio_proc_t *audio_proc_create_src_file_opus(const char *filepath);
audio_proc_t *audio_proc_create_src_stream();

#endif
