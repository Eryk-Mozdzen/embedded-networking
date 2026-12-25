#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <ff.h>
#include <mad.h>

#include "audio.h"

#define SRC_INPUT_SIZE 4096

typedef struct {
    struct mad_stream mad_stream;
    struct mad_frame mad_frame;
    struct mad_synth mad_synth;
    FIL file;
    uint8_t input[SRC_INPUT_SIZE + MAD_BUFFER_GUARD];
    uint16_t pcm_frames;
    uint16_t pcm_pos;
    audio_rate_t output_rate;
    uint8_t eof;
    uint8_t guard_added;
    uint8_t finished;
} file_mp3_t;

static int16_t to_s16(mad_fixed_t sample) {
    sample += (1L << (MAD_F_FRACBITS - 16));
    sample >>= (MAD_F_FRACBITS + 1 - 16);
    if(sample > 32767) {
        sample = 32767;
    }
    if(sample < -32768) {
        sample = -32768;
    }
    return (int16_t)sample;
}

static int refill(file_mp3_t *data) {
    const uint8_t *next = data->mad_stream.next_frame;
    unsigned int leftover = 0;
    UINT br = 0;

    if(data->eof && data->guard_added) {
        data->finished = 1;
        return 0;
    }

    if(data->mad_stream.buffer && next && (next >= data->mad_stream.buffer) &&
       (next <= data->mad_stream.bufend)) {
        leftover = (unsigned int)(data->mad_stream.bufend - next);
        memmove(data->input, next, leftover);
    }

    if(!data->eof && (leftover < SRC_INPUT_SIZE)) {
        const UINT capacity = SRC_INPUT_SIZE - leftover;
        if(f_read(&data->file, data->input + leftover, capacity, &br) != FR_OK) {
            data->finished = 1;
            return 0;
        }
        if(br < capacity) {
            data->eof = 1;
        }
    }

    unsigned int length = leftover + br;
    if(data->eof && !data->guard_added) {
        memset(data->input + length, 0, MAD_BUFFER_GUARD);
        length += MAD_BUFFER_GUARD;
        data->guard_added = 1;
    }
    if(length == 0) {
        data->finished = 1;
        return 0;
    }

    mad_stream_buffer(&data->mad_stream, data->input, length);
    return 1;
}

static int decode_frame(file_mp3_t *data) {
    while(!data->finished) {
        if(data->mad_stream.buffer == NULL) {
            if(!refill(data)) {
                return 0;
            }
        }
        if(mad_frame_decode(&data->mad_frame, &data->mad_stream) == 0) {
            audio_rate_t rate;
            switch(data->mad_frame.header.samplerate) {
                case 8000: {
                    rate = AUDIO_RATE_8;
                } break;
                case 44100: {
                    rate = AUDIO_RATE_44_1;
                } break;
                case 48000: {
                    rate = AUDIO_RATE_48;
                } break;
                default: {
                    data->finished = 1;
                    return 0;
                } break;
            }
            if(data->output_rate != rate) {
                audio_dev_set_rate(AUDIO_DEV_OUT, rate);
                data->output_rate = rate;
            }

            mad_synth_frame(&data->mad_synth, &data->mad_frame);
            struct mad_pcm *pcm = &data->mad_synth.pcm;
            data->pcm_frames = pcm->length;
            data->pcm_pos = 0;
            return data->pcm_frames != 0;
        }
        if(data->mad_stream.error == MAD_ERROR_BUFLEN) {
            if(!refill(data)) {
                return 0;
            }
        } else {
            if(data->mad_stream.error == MAD_ERROR_NOMEM) {
                data->finished = 1;
                return 0;
            }
            if(data->mad_stream.this_frame &&
               data->mad_stream.next_frame <= data->mad_stream.this_frame) {
                if((data->mad_stream.this_frame + 1) >= data->mad_stream.bufend) {
                    if(!refill(data)) {
                        return 0;
                    }
                } else {
                    data->mad_stream.next_frame = data->mad_stream.this_frame + 1;
                }
            }
            data->mad_stream.error = MAD_ERROR_NONE;
        }
    }
    return 0;
}

static bool src_process(void *user) {
    file_mp3_t *data = user;

    while(!audio_dev_is_half_full(AUDIO_DEV_OUT)) {
        if(data->pcm_pos >= data->pcm_frames) {
            if(!decode_frame(data)) {
                break;
            }
        }

        struct mad_pcm *pcm = &data->mad_synth.pcm;
        const int16_t l = to_s16(pcm->samples[0][data->pcm_pos]);
        const int16_t r = (pcm->channels == 2) ? to_s16(pcm->samples[1][data->pcm_pos]) : l;
        const int16_t mono = (l + r) / 2;
        fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), &mono, sizeof(mono));

        data->pcm_pos++;
    }

    return data->finished;
}

static void src_destroy(void *user) {
    file_mp3_t *data = user;
    f_close(&data->file);
    mad_stream_finish(&data->mad_stream);
    mad_frame_finish(&data->mad_frame);
    mad_synth_finish(&data->mad_synth);
    free(data);
}

audio_proc_t *audio_proc_create_src_file_mp3(const char *filepath) {
    file_mp3_t *data = malloc(sizeof(file_mp3_t));
    if(data == NULL) {
        return NULL;
    }

    memset(data, 0, sizeof(file_mp3_t));

    mad_stream_init(&data->mad_stream);
    mad_frame_init(&data->mad_frame);
    mad_synth_init(&data->mad_synth);

    const FRESULT res = f_open(&data->file, filepath, FA_OPEN_EXISTING | FA_READ);
    if(res != FR_OK) {
        mad_stream_finish(&data->mad_stream);
        mad_frame_finish(&data->mad_frame);
        mad_synth_finish(&data->mad_synth);
        free(data);
        return NULL;
    }

    audio_proc_t *proc = audio_proc_create(src_process, src_destroy, data);
    if(proc == NULL) {
        f_close(&data->file);
        mad_stream_finish(&data->mad_stream);
        mad_frame_finish(&data->mad_frame);
        mad_synth_finish(&data->mad_synth);
        free(data);
        return NULL;
    }

    return proc;
}
