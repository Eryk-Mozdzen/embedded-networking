#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <ff.h>
#include <mad.h>

#include "audio.h"

#define FILE_MP3_INPUT_SIZE 4096

typedef struct {
    struct mad_stream mad_stream;
    struct mad_header mad_header;
    struct mad_frame mad_frame;
    struct mad_synth mad_synth;
    FIL file;
    uint8_t input[FILE_MP3_INPUT_SIZE + MAD_BUFFER_GUARD];
    uint16_t pcm_frames;
    uint16_t pcm_pos;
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

static int refill(file_mp3_t *mp3) {
    const uint8_t *next = mp3->mad_stream.next_frame;
    unsigned int leftover = 0;
    UINT br = 0;

    if(mp3->mad_stream.buffer && next && (next <= mp3->mad_stream.bufend)) {
        leftover = (unsigned int)(mp3->mad_stream.bufend - next);
        memmove(mp3->input, next, leftover);
    }

    if(leftover >= FILE_MP3_INPUT_SIZE) {
        memmove(mp3->input, mp3->input + leftover - MAD_BUFFER_GUARD, MAD_BUFFER_GUARD);
        leftover = MAD_BUFFER_GUARD;
    }

    if(!mp3->eof && (leftover < FILE_MP3_INPUT_SIZE)) {
        const FRESULT res =
            f_read(&mp3->file, mp3->input + leftover, FILE_MP3_INPUT_SIZE - leftover, &br);
        if(res != FR_OK) {
            mp3->finished = 1;
            return 0;
        }
        if(br == 0) {
            mp3->eof = 1;
        }
    }

    unsigned int length = leftover + br;
    if(mp3->eof && !mp3->guard_added) {
        memset(mp3->input + length, 0, MAD_BUFFER_GUARD);
        length += MAD_BUFFER_GUARD;
        mp3->guard_added = 1;
    }
    if(length == 0) {
        mp3->finished = 1;
        return 0;
    }

    mad_stream_buffer(&mp3->mad_stream, mp3->input, length);

    return 1;
}

static int decode_frame(file_mp3_t *mp3) {
    while(!mp3->finished) {
        if(mp3->mad_stream.buffer == NULL) {
            if(!refill(mp3)) {
                return 0;
            }
        }
        if(mad_frame_decode(&mp3->mad_frame, &mp3->mad_stream) == 0) {
            mad_synth_frame(&mp3->mad_synth, &mp3->mad_frame);
            mp3->pcm_frames = mp3->mad_synth.pcm.length;
            mp3->pcm_pos = 0;
            return (mp3->pcm_frames != 0);
        }
        if(mp3->mad_stream.error == MAD_ERROR_BUFLEN) {
            if(mp3->eof && mp3->guard_added) {
                mp3->finished = 1;
                return 0;
            }
            if(!refill(mp3)) {
                return 0;
            }
        } else {
            if(mp3->mad_stream.error == MAD_ERROR_NOMEM) {
                mp3->finished = 1;
                return 0;
            }
            if(mp3->mad_stream.this_frame &&
               (mp3->mad_stream.next_frame <= mp3->mad_stream.this_frame)) {
                if((mp3->mad_stream.this_frame + 1) >= mp3->mad_stream.bufend) {
                    if(!refill(mp3)) {
                        return 0;
                    }
                } else {
                    mp3->mad_stream.next_frame = mp3->mad_stream.this_frame + 1;
                }
            }
            mp3->mad_stream.error = MAD_ERROR_NONE;
        }
    }
    return 0;
}

static bool src_process(void *data) {
    file_mp3_t *mp3 = data;

    if(mp3->finished) {
        return true;
    }

    while(!audio_dev_is_half_full(AUDIO_DEV_OUT) && !mp3->finished) {
        if(mp3->pcm_pos >= mp3->pcm_frames) {
            if(!decode_frame(mp3)) {
                break;
            }
        }

        const struct mad_pcm *pcm = &mp3->mad_synth.pcm;

        if(pcm->channels == 2) {
            const int16_t l = to_s16(pcm->samples[0][mp3->pcm_pos]);
            const int16_t r = to_s16(pcm->samples[1][mp3->pcm_pos]);

            const int16_t mono = (l + r) / 2;
            fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), &mono, sizeof(mono));
        } else if(pcm->channels == 1) {
            const int16_t mono = to_s16(pcm->samples[0][mp3->pcm_pos]);
            fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), &mono, sizeof(mono));
        } else {
            mp3->finished = 1;
            break;
        }
        mp3->pcm_pos += 1;
    }

    return mp3->finished && (mp3->pcm_pos >= mp3->pcm_frames);
}

static void src_destroy(void *data) {
    file_mp3_t *mp3 = data;
    f_close(&mp3->file);
    mad_stream_finish(&mp3->mad_stream);
    mad_header_finish(&mp3->mad_header);
    mad_frame_finish(&mp3->mad_frame);
    mad_synth_finish(&mp3->mad_synth);
    free(mp3);
}

audio_proc_t *audio_proc_create_src_file_mp3(const char *filepath) {
    file_mp3_t *data = malloc(sizeof(file_mp3_t));
    if(data == NULL) {
        return NULL;
    }

    memset(data, 0, sizeof(file_mp3_t));

    mad_stream_init(&data->mad_stream);
    mad_header_init(&data->mad_header);
    mad_frame_init(&data->mad_frame);
    mad_synth_init(&data->mad_synth);

    const FRESULT res = f_open(&data->file, filepath, FA_OPEN_EXISTING | FA_READ);
    if(res != FR_OK) {
        mad_stream_finish(&data->mad_stream);
        mad_header_finish(&data->mad_header);
        mad_frame_finish(&data->mad_frame);
        mad_synth_finish(&data->mad_synth);
        free(data);
        return NULL;
    }

    int header_found = 0;
    while(!data->finished) {
        if((data->mad_stream.buffer == NULL) && !refill(data)) {
            break;
        }
        if(mad_header_decode(&data->mad_header, &data->mad_stream) == 0) {
            data->mad_frame.header = data->mad_header;
            data->mad_frame.header.flags |= MAD_FLAG_INCOMPLETE;
            header_found = 1;
            break;
        }
        if(data->mad_stream.error == MAD_ERROR_BUFLEN) {
            if(data->eof && data->guard_added) {
                data->finished = 1;
                break;
            }
            if(!refill(data)) {
                break;
            }
        } else if(data->mad_stream.error == MAD_ERROR_NOMEM) {
            data->finished = 1;
            break;
        } else {
            data->mad_stream.error = MAD_ERROR_NONE;
        }
    }

    if(!header_found) {
        f_close(&data->file);
        mad_stream_finish(&data->mad_stream);
        mad_header_finish(&data->mad_header);
        mad_frame_finish(&data->mad_frame);
        mad_synth_finish(&data->mad_synth);
        free(data);
        return NULL;
    }

    audio_rate_t rate = AUDIO_RATE_NONE;
    switch(data->mad_header.samplerate) {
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
        } break;
    }

    if(rate == AUDIO_RATE_NONE) {
        f_close(&data->file);
        mad_stream_finish(&data->mad_stream);
        mad_header_finish(&data->mad_header);
        mad_frame_finish(&data->mad_frame);
        mad_synth_finish(&data->mad_synth);
        free(data);
        return NULL;
    }

    audio_proc_t *proc = audio_proc_create(src_process, src_destroy, data);
    if(proc == NULL) {
        f_close(&data->file);
        mad_stream_finish(&data->mad_stream);
        mad_header_finish(&data->mad_header);
        mad_frame_finish(&data->mad_frame);
        mad_synth_finish(&data->mad_synth);
        free(data);
        return NULL;
    }

    audio_dev_set_rate(AUDIO_DEV_OUT, rate);

    return proc;
}
