#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <ff.h>
#include <opus.h>

#include "audio.h"

#define FILE_OPUS_MAX_PACKET_SIZE 512
#define FILE_OPUS_MAX_FRAME_SIZE  960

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
} file_opus_t;

static int next_page(file_opus_t *data) {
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

static int next_packet(file_opus_t *data, int discard) {
    data->packet_length = 0;

    while(1) {
        UINT br;
        int ret;

        if(data->seg_idx >= data->nseg) {
            ret = next_page(data);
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

static int parse_head(file_opus_t *data) {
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

static bool src_process(void *user) {
    file_opus_t *data = user;

    int ret = 0;

    while(data->active && !audio_dev_is_half_full(AUDIO_DEV_OUT)) {
        ret = next_packet(data, data->stage == 1);
        if(ret) {
            if((ret > 0) && (data->stage < 2)) {
                ret = -2;
            }
            break;
        }

        if(data->stage == 0) {
            ret = parse_head(data);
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

        const int n = opus_decode(data->decoder, data->packet_data, data->packet_length, data->pcm,
                                  FILE_OPUS_MAX_FRAME_SIZE, 0);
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
            fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), data->pcm + off, cnt * sizeof(int16_t));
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

    return !data->active;
}

static void src_destroy(void *user) {
    file_opus_t *data = user;
    opus_decoder_destroy(data->decoder);
    free(data->pcm);
    free(data);
}

audio_proc_t *audio_proc_create_src_file_opus(const char *filepath) {
    file_opus_t *data = malloc(sizeof(file_opus_t));
    if(data == NULL) {
        return NULL;
    }

    memset(data, 0, sizeof(file_opus_t));

    const FRESULT res = f_open(&data->file, filepath, FA_OPEN_EXISTING | FA_READ);
    if(res != FR_OK) {
        free(data);
        return NULL;
    }

    // get decoder parameters from the file header
    data->rate = 48000;
    data->channels = 2;

    data->pcm = malloc(FILE_OPUS_MAX_FRAME_SIZE * data->channels * sizeof(int16_t));
    if(data->pcm == NULL) {
        f_close(&data->file);
        free(data);
        return NULL;
    }

    data->decoder = opus_decoder_create(data->rate, data->channels, NULL);
    if(data->decoder == NULL) {
        f_close(&data->file);
        free(data->pcm);
        free(data);
        return NULL;
    }

    if(opus_decoder_ctl(data->decoder, OPUS_RESET_STATE) != OPUS_OK) {
        f_close(&data->file);
        opus_decoder_destroy(data->decoder);
        free(data->pcm);
        free(data);
        return NULL;
    }

    data->limit = -1;
    data->active = 1;

    audio_proc_t *proc = audio_proc_create(src_process, src_destroy, data);
    if(proc == NULL) {
        f_close(&data->file);
        opus_decoder_destroy(data->decoder);
        free(data->pcm);
        free(data);
        return NULL;
    }

    audio_dev_set_rate(AUDIO_DEV_OUT, AUDIO_RATE_48);

    return proc;
}
