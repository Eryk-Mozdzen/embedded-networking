#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <ff.h>
#include <mad.h>
#include <opus.h>

#include "audio.h"

#define FILE_MP3_INPUT_SIZE 4096

#define FILE_OPUS_MAX_PACKET_SIZE 512
#define FILE_OPUS_MAX_FRAME_SIZE  960

typedef enum {
    AUDIO_SRC_FILE_WAV,
    AUDIO_SRC_FILE_MP3,
    AUDIO_SRC_FILE_OPUS,
    AUDIO_SRC_STREAM,
} audio_src_type_t;

typedef struct {
    FIL file;
    uint16_t channels;
    uint32_t remaining;
} audio_src_file_wav_t;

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
    uint8_t channels;
} audio_src_file_mp3_t;

typedef struct {
    FIL file;
    OpusDecoder *decoder;
    uint32_t rate;
    uint32_t channels;
    uint8_t packet_data[FILE_OPUS_MAX_PACKET_SIZE];
    uint32_t packet_length;
    int16_t *pcm;
    int64_t emitted;
    int64_t limit;
    uint32_t to_skip;
    uint32_t pre_skip;
    uint32_t input_rate;
    int file_channels;
    uint8_t stage;
    uint8_t nseg;
    uint8_t seg_idx;
    uint8_t active;
    uint8_t lace[255];
} audio_src_file_opus_t;

struct audio_src {
    audio_src_type_t type;
    void *data;
};

static int16_t file_mp3_to_s16(mad_fixed_t sample) {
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

static int file_mp3_refill(audio_src_file_mp3_t *data) {
    const uint8_t *next = data->mad_stream.next_frame;
    unsigned int leftover = 0;
    UINT br = 0;

    if(data->mad_stream.buffer && next && (next <= data->mad_stream.bufend)) {
        leftover = (unsigned int)(data->mad_stream.bufend - next);
        memmove(data->input, next, leftover);
    }

    if(!data->eof && (leftover < FILE_MP3_INPUT_SIZE)) {
        const FRESULT res =
            f_read(&data->file, data->input + leftover, FILE_MP3_INPUT_SIZE - leftover, &br);
        if(res != FR_OK) {
            data->finished = 1;
            return 0;
        }
        if(br == 0) {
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

static int file_mp3_decode_frame(audio_src_file_mp3_t *data) {
    while(!data->finished) {
        if(data->mad_stream.buffer == NULL) {
            if(!file_mp3_refill(data)) {
                return 0;
            }
        }
        if(mad_frame_decode(&data->mad_frame, &data->mad_stream) == 0) {
            mad_synth_frame(&data->mad_synth, &data->mad_frame);
            data->pcm_frames = data->mad_synth.pcm.length;
            data->pcm_pos = 0;
            return (data->pcm_frames != 0);
        }
        if(data->mad_stream.error == MAD_ERROR_BUFLEN) {
            if(!file_mp3_refill(data)) {
                return 0;
            }
        } else {
            if(data->mad_stream.error == MAD_ERROR_NOMEM) {
                data->finished = 1;
                return 0;
            }
            if(data->mad_stream.this_frame &&
               (data->mad_stream.next_frame <= data->mad_stream.this_frame)) {
                if((data->mad_stream.this_frame + 1) >= data->mad_stream.bufend) {
                    if(!file_mp3_refill(data)) {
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

static int file_opus_next_page(audio_src_file_opus_t *data) {
    UINT br;

    uint8_t hdr[27];
    if(f_read(&data->file, hdr, sizeof(hdr), &br) != FR_OK) {
        return -2;
    }
    if(br != sizeof(hdr)) {
        return 1;
    }
    if((memcmp(hdr, "OggS", 4) != 0) || (hdr[4] != 0)) {
        return -2;
    }

    int64_t granule = 0;
    for(int k = 7; k >= 0; k--) {
        granule = (granule << 8) | hdr[6 + k];
    }

    data->nseg = hdr[26];
    data->seg_idx = 0;
    if((f_read(&data->file, data->lace, data->nseg, &br) != FR_OK) || (br != data->nseg)) {
        return -2;
    }

    if((hdr[5] & 0x04) && granule >= (int64_t)data->pre_skip) {
        data->limit = ((granule - (int64_t)data->pre_skip) * data->rate) / 48000;
    }

    return 0;
}

static int file_opus_next_packet(audio_src_file_opus_t *data, int discard) {
    data->packet_length = 0;

    while(1) {
        UINT br;
        int ret;

        if(data->seg_idx >= data->nseg) {
            ret = file_opus_next_page(data);
            if(ret) {
                return ret;
            }
            continue;
        }

        const uint8_t l = data->lace[data->seg_idx++];

        if(discard) {
            if(f_lseek(&data->file, f_tell(&data->file) + l) != FR_OK) {
                return -2;
            }
        } else {
            if((data->packet_length + l) > FILE_OPUS_MAX_PACKET_SIZE) {
                return -3;
            }
            if((f_read(&data->file, data->packet_data + data->packet_length, l, &br) != FR_OK) ||
               (br != l)) {
                return -2;
            }
            data->packet_length += l;
        }

        if(l < 255) {
            return 0;
        }
    }
}

static int file_opus_parse_head(audio_src_file_opus_t *data) {
    const uint8_t *d = data->packet_data;

    if((data->packet_length < 19) || (memcmp(d, "OpusHead", 8) != 0)) {
        return -4;
    }
    if((d[8] >> 4) != 0) {
        return -4;
    }

    data->file_channels = d[9];
    if((d[18] != 0) || (data->file_channels < 1) || (data->file_channels > (int)data->channels)) {
        return -5;
    }

    data->pre_skip = (uint32_t)d[10] | ((uint32_t)d[11] << 8);
    data->input_rate = (uint32_t)d[12] | ((uint32_t)d[13] << 8) | ((uint32_t)d[14] << 16) |
                       ((uint32_t)d[15] << 24);
    data->to_skip = (uint32_t)(((uint64_t)data->pre_skip * data->rate) / 48000u);
    return 0;
}

audio_src_t *audio_src_create_file_wav(const char *filepath) {
    audio_src_t *src = malloc(sizeof(audio_src_t));
    if(src == NULL) {
        return NULL;
    }

    src->type = AUDIO_SRC_FILE_WAV;
    src->data = malloc(sizeof(audio_src_file_wav_t));
    if(src->data == NULL) {
        free(src);
        return NULL;
    }

    audio_src_file_wav_t *data = src->data;

    UINT br;
    FRESULT res;

    res = f_open(&data->file, filepath, FA_OPEN_EXISTING | FA_READ);
    if(res != FR_OK) {
        free(src->data);
        free(src);
        return NULL;
    }

    uint8_t master_riff_chunk[12];
    res = f_read(&data->file, master_riff_chunk, sizeof(master_riff_chunk), &br);
    if((res != FR_OK) || (br != sizeof(master_riff_chunk)) ||
       (memcmp(&master_riff_chunk[0], "RIFF", 4) != 0) ||
       (memcmp(&master_riff_chunk[8], "WAVE", 4) != 0)) {
        f_close(&data->file);
        free(src->data);
        free(src);
        return NULL;
    }

    audio_rate_t rate = AUDIO_RATE_NONE;
    bool fmt_found = false;
    while(1) {
        uint8_t id[4];
        uint32_t size;
        res = f_read(&data->file, id, sizeof(id), &br);
        if((res != FR_OK) || (br != sizeof(id))) {
            f_close(&data->file);
            free(src->data);
            free(src);
            return NULL;
        }
        res = f_read(&data->file, &size, sizeof(size), &br);
        if((res != FR_OK) || (br != sizeof(size))) {
            f_close(&data->file);
            free(src->data);
            free(src);
            return NULL;
        }

        if(memcmp(id, "fmt ", sizeof(id)) == 0) {
            uint8_t chunk[16];
            if(size < sizeof(chunk)) {
                f_close(&data->file);
                free(src->data);
                free(src);
                return NULL;
            }
            res = f_read(&data->file, chunk, sizeof(chunk), &br);
            if((res != FR_OK) || (br != sizeof(chunk))) {
                f_close(&data->file);
                free(src->data);
                free(src);
                return NULL;
            }
            const uint16_t format = (((uint16_t)chunk[1]) << 8) | (((uint16_t)chunk[0]));
            const uint16_t channels = (((uint16_t)chunk[3]) << 8) | (((uint16_t)chunk[2]));
            const uint32_t frequency = (((uint32_t)chunk[7]) << 24) | (((uint32_t)chunk[6]) << 16) |
                                       (((uint32_t)chunk[5]) << 8) | (((uint32_t)chunk[4]));
            const uint16_t bits = (((uint16_t)chunk[15]) << 8) | (((uint16_t)chunk[14]));
            if((format != 1) || ((channels != 1) && (channels != 2)) ||
               ((frequency != 8000) && (frequency != 44100) && (frequency != 48000)) ||
               (bits != 16)) {
                f_close(&data->file);
                free(src->data);
                free(src);
                return NULL;
            }
            switch(frequency) {
                case 8000: {
                    rate = AUDIO_RATE_8;
                } break;
                case 44100: {
                    rate = AUDIO_RATE_44_1;
                } break;
                case 48000: {
                    rate = AUDIO_RATE_48;
                } break;
            }
            data->channels = channels;
            fmt_found = true;
            continue;
        }

        if(memcmp(id, "data", sizeof(id)) == 0) {
            if(!fmt_found) {
                f_close(&data->file);
                free(src->data);
                free(src);
                return NULL;
            }
            data->remaining = size;
            break;
        }

        res = f_lseek(&data->file, f_tell(&data->file) + size + (size & 1));
        if(res != FR_OK) {
            f_close(&data->file);
            free(src->data);
            free(src);
            return NULL;
        }
    }

    audio_dev_set_rate(AUDIO_DEV_OUT, rate);

    return src;
}

audio_src_t *audio_src_create_file_mp3(const char *filepath) {
    audio_src_t *src = malloc(sizeof(audio_src_t));
    if(src == NULL) {
        return NULL;
    }

    src->type = AUDIO_SRC_FILE_MP3;
    src->data = malloc(sizeof(audio_src_file_mp3_t));
    if(src->data == NULL) {
        free(src);
        return NULL;
    }

    memset(src->data, 0, sizeof(audio_src_file_mp3_t));

    audio_src_file_mp3_t *data = src->data;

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
        free(src->data);
        free(src);
        return NULL;
    }

    audio_rate_t rate = AUDIO_RATE_NONE;

    while(1) {
        if(data->pcm_pos >= data->pcm_frames) {
            if(!file_mp3_decode_frame(data)) {
                break;
            }
        }

        if(mad_header_decode(&data->mad_header, &data->mad_stream) == 0) {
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
            }
            switch(data->mad_header.mode) {
                case MAD_MODE_SINGLE_CHANNEL: {
                    data->channels = 1;
                } break;
                case MAD_MODE_DUAL_CHANNEL: {
                    rate = AUDIO_RATE_NONE;
                } break;
                case MAD_MODE_JOINT_STEREO: {
                    data->channels = 2;
                } break;
                case MAD_MODE_STEREO: {
                    data->channels = 2;
                } break;
            }
        }
        if(MAD_RECOVERABLE(data->mad_stream.error)) {
            continue;
        }
        break;
    }

    if(rate == AUDIO_RATE_NONE) {
        mad_stream_finish(&data->mad_stream);
        mad_header_finish(&data->mad_header);
        mad_frame_finish(&data->mad_frame);
        mad_synth_finish(&data->mad_synth);
        free(src->data);
        free(src);
        return NULL;
    }

    audio_dev_set_rate(AUDIO_DEV_OUT, rate);

    return src;
}

audio_src_t *audio_src_create_file_opus(const char *filepath) {
    audio_src_t *src = malloc(sizeof(audio_src_t));
    if(src == NULL) {
        return NULL;
    }

    src->type = AUDIO_SRC_FILE_OPUS;
    src->data = malloc(sizeof(audio_src_file_opus_t));
    if(src->data == NULL) {
        free(src);
        return NULL;
    }

    audio_src_file_opus_t *data = src->data;

    memset(data, 0, sizeof(audio_src_file_opus_t));

    const FRESULT res = f_open(&data->file, filepath, FA_OPEN_EXISTING | FA_READ);
    if(res != FR_OK) {
        free(src->data);
        free(src);
        return NULL;
    }

    // get decoder parameters from the file header
    data->rate = 48000;
    data->channels = 2;

    data->pcm = malloc(FILE_OPUS_MAX_FRAME_SIZE * data->channels * sizeof(int16_t));
    if(data->pcm == NULL) {
        f_close(&data->file);
        free(src->data);
        free(src);
        return NULL;
    }

    data->decoder = opus_decoder_create(data->rate, data->channels, NULL);
    if(data->decoder == NULL) {
        f_close(&data->file);
        free(data->pcm);
        free(src->data);
        free(src);
        return NULL;
    }

    if(opus_decoder_ctl(data->decoder, OPUS_RESET_STATE) != OPUS_OK) {
        f_close(&data->file);
        opus_decoder_destroy(data->decoder);
        free(data->pcm);
        free(src->data);
        free(src);
        return NULL;
    }

    data->limit = -1;
    data->active = 1;

    audio_dev_set_rate(AUDIO_DEV_OUT, AUDIO_RATE_48);

    return src;
}

void audio_src_destroy(audio_src_t *src) {
    switch(src->type) {
        case AUDIO_SRC_FILE_WAV: {
            audio_src_file_wav_t *data = src->data;
            f_close(&data->file);
            free(src->data);
            free(src);
        } break;
        case AUDIO_SRC_FILE_MP3: {
            audio_src_file_mp3_t *data = src->data;
            f_close(&data->file);
            mad_stream_finish(&data->mad_stream);
            mad_header_finish(&data->mad_header);
            mad_frame_finish(&data->mad_frame);
            mad_synth_finish(&data->mad_synth);
            free(src->data);
            free(src);
        } break;
        case AUDIO_SRC_FILE_OPUS: {
            audio_src_file_opus_t *data = src->data;
            opus_decoder_destroy(data->decoder);
            free(data->pcm);
            free(src->data);
            free(src);
        } break;
        case AUDIO_SRC_STREAM: {

        } break;
    }
}

bool audio_src_process(audio_src_t *src) {
    switch(src->type) {
        case AUDIO_SRC_FILE_WAV: {
            audio_src_file_wav_t *data = src->data;
            UINT br;
            FRESULT res;
            while(!audio_dev_is_half_full(AUDIO_DEV_OUT)) {
                if(data->remaining == 0) {
                    return true;
                }
                if(data->channels == 1) {
                    int16_t sample;
                    res = f_read(&data->file, &sample, sizeof(sample), &br);
                    if((res != FR_OK) || (br != sizeof(sample))) {
                        return false;
                    }
                    data->remaining -= br;
                    fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), &sample, sizeof(sample));
                } else if(data->channels == 2) {
                    uint8_t sample[4];
                    res = f_read(&data->file, sample, sizeof(sample), &br);
                    if((res != FR_OK) || (br != sizeof(sample))) {
                        return false;
                    }
                    data->remaining -= br;
                    const int16_t l = (((int16_t)sample[1]) << 8) | (((int16_t)sample[0]));
                    const int16_t r = (((int16_t)sample[3]) << 8) | (((int16_t)sample[2]));
                    const int16_t mono = (l + r) / 2;
                    fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), &mono, sizeof(mono));
                }
            }
        } break;
        case AUDIO_SRC_FILE_MP3: {
            audio_src_file_mp3_t *data = src->data;
            if(data->finished) {
                return true;
            }
            while(!audio_dev_is_half_full(AUDIO_DEV_OUT) && !data->finished) {
                if(data->pcm_pos >= data->pcm_frames) {
                    if(!file_mp3_decode_frame(data)) {
                        break;
                    }
                }

                const struct mad_pcm *pcm = &data->mad_synth.pcm;

                if(pcm->channels == 2) {
                    const int16_t l = file_mp3_to_s16(pcm->samples[0][data->pcm_pos]);
                    const int16_t r = file_mp3_to_s16(pcm->samples[1][data->pcm_pos]);

                    const int16_t mono = (l + r) / 2;
                    fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), &mono, sizeof(mono));

                    data->pcm_pos += 1;
                }
            }
        } break;
        case AUDIO_SRC_FILE_OPUS: {
            audio_src_file_opus_t *data = src->data;

            int ret = 0;

            while(data->active && !audio_dev_is_half_full(AUDIO_DEV_OUT)) {
                ret = file_opus_next_packet(data, data->stage == 1);
                if(ret) {
                    if((ret > 0) && (data->stage < 2)) {
                        ret = -2;
                    }
                    break;
                }

                if(data->stage == 0) {
                    ret = file_opus_parse_head(data);
                    if(ret) {
                        break;
                    }
                    data->stage = 1;
                    continue;
                }
                if(data->stage == 1) {
                    data->stage = 2;
                    continue;
                }
                if(data->packet_length == 0) {
                    continue;
                }

                const int n = opus_decode(data->decoder, data->packet_data, data->packet_length,
                                          data->pcm, FILE_OPUS_MAX_FRAME_SIZE, 0);
                if(n <= 0) {
                    continue;
                }

                int off = 0;
                if(data->to_skip) {
                    off = (n < (int)data->to_skip) ? n : (int)data->to_skip;
                    data->to_skip -= (uint32_t)off;
                }
                int cnt = n - off;

                if((data->limit >= 0) && ((data->emitted + cnt) > data->limit)) {
                    cnt = (data->limit > data->emitted) ? (int)(data->limit - data->emitted) : 0;
                }

                if(cnt <= 0) {
                    if((data->limit >= 0) && (data->emitted >= data->limit)) {
                        ret = 1;
                        break;
                    }
                    continue;
                }

                data->emitted += cnt;

                if(data->channels == 1) {
                    fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), data->pcm + off,
                               cnt * sizeof(int16_t));
                } else if(data->channels == 2) {
                    for(int k = 0; k < cnt; k++) {
                        const int16_t l = (data->pcm + (2 * off))[(2 * k) + 0];
                        const int16_t r = (data->pcm + (2 * off))[(2 * k) + 1];
                        const int16_t mono = (l + r) / 2;
                        fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), &mono, sizeof(mono));
                    }
                }
            }

            if(ret) {
                data->active = 0;
                return (ret > 0);
            }
        } break;
        case AUDIO_SRC_STREAM: {

        } break;
    }

    return false;
}
