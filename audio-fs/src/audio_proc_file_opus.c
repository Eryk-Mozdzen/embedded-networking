#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <ff.h>
#include <opus.h>

#include "audio.h"

#define SRC_OPUS_MAX_PACKET_SIZE    1275
#define SRC_OPUS_MAX_FRAME_SIZE     5760
#define SRC_OPUS_INITIAL_FRAME_SIZE 960

#define SINK_OPUS_RATE        8000
#define SINK_OPUS_CHANNELS    1
#define SINK_OPUS_APPLICATION OPUS_APPLICATION_RESTRICTED_LOWDELAY
#define SINK_OPUS_FRAME       160
#define SINK_OPUS_PACKET_MAX  1275

typedef struct {
    FIL file;
    OpusDecoder *decoder;
    uint32_t rate;
    uint32_t channels;
    uint8_t packet_data[SRC_OPUS_MAX_PACKET_SIZE];
    uint32_t packet_length;
    int16_t *pcm;
    uint32_t pcm_capacity;
    int64_t emitted;
    int64_t limit;
    uint16_t pcm_frames;
    uint16_t pcm_pos;
    uint32_t to_skip;
    uint32_t pre_skip;
    uint32_t input_rate;
    int file_channels;
    uint8_t stage;
    uint8_t nseg;
    uint8_t seg_idx;
    uint8_t active;
    uint8_t lace[255];
} file_opus_src_t;

typedef struct {
    FIL file;
    OpusEncoder *encoder;
    int16_t pcm[SINK_OPUS_FRAME];
    uint8_t packet[SINK_OPUS_PACKET_MAX];
    uint16_t pcm_count;
    uint16_t pre_skip;
    uint32_t page_sequence;
    uint64_t granule_position;
    uint8_t failed;
} file_opus_sink_t;

static int next_page(file_opus_src_t *data) {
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

    if((hdr[5] & 0x04) && (granule >= (int64_t)data->pre_skip)) {
        data->limit = ((granule - (int64_t)data->pre_skip) * data->rate) / 48000;
    }

    return 0;
}

static int next_packet(file_opus_src_t *data, int discard) {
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
            if((data->packet_length + l) > SRC_OPUS_MAX_PACKET_SIZE) {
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

static int parse_head(file_opus_src_t *data) {
    const uint8_t *d = data->packet_data;

    if((data->packet_length < 19) || (memcmp(d, "OpusHead", 8) != 0)) {
        return -4;
    }
    if((d[8] >> 4) != 0) {
        return -4;
    }

    data->file_channels = d[9];
    if((d[18] != 0) || (data->file_channels < 1) || (data->file_channels > 2)) {
        return -5;
    }

    data->pre_skip = (uint32_t)d[10] | ((uint32_t)d[11] << 8);
    data->input_rate = (uint32_t)d[12] | ((uint32_t)d[13] << 8) | ((uint32_t)d[14] << 16) |
                       ((uint32_t)d[15] << 24);
    if((data->input_rate != 0) && (data->input_rate != 8000) && (data->input_rate != 48000)) {
        return -5;
    }
    switch(data->input_rate) {
        case 8000: {
            data->rate = 8000;
            audio_dev_set_rate(AUDIO_DEV_OUT, AUDIO_RATE_8);
        } break;
        default: {
            data->rate = 48000;
            audio_dev_set_rate(AUDIO_DEV_OUT, AUDIO_RATE_48);
        } break;
    }

    data->channels = (uint32_t)data->file_channels;
    data->to_skip = (uint32_t)(((uint64_t)data->pre_skip * data->rate) / 48000u);

    data->decoder = opus_decoder_create(data->rate, data->channels, NULL);
    if(data->decoder == NULL) {
        return -6;
    }
    if(opus_decoder_ctl(data->decoder, OPUS_RESET_STATE) != OPUS_OK) {
        opus_decoder_destroy(data->decoder);
        data->decoder = NULL;
        return -6;
    }

    data->pcm_capacity = SRC_OPUS_INITIAL_FRAME_SIZE;
    data->pcm = malloc(data->pcm_capacity * data->channels * sizeof(int16_t));
    if(data->pcm == NULL) {
        opus_decoder_destroy(data->decoder);
        data->decoder = NULL;
        return -6;
    }

    return 0;
}

static bool src_process(void *user) {
    file_opus_src_t *data = user;
    fifo_t *fifo = audio_dev_get_fifo(AUDIO_DEV_OUT);

    int ret = 0;

    while(data->active) {
        const uint32_t fifo_size_bytes = fifo_size(fifo);
        const uint32_t fifo_free_bytes = sizeof(fifo->buffer) - 1U - fifo_size_bytes;
        if(fifo_free_bytes < sizeof(int16_t)) {
            break;
        }

        if(data->pcm_pos < data->pcm_frames) {
            int16_t sample;
            if(data->channels == 1) {
                sample = data->pcm[data->pcm_pos];
            } else {
                const int16_t l = data->pcm[(2U * data->pcm_pos) + 0U];
                const int16_t r = data->pcm[(2U * data->pcm_pos) + 1U];
                sample = (l + r) / 2;
            }

            if((data->limit >= 0) && (data->emitted >= data->limit)) {
                ret = 1;
                break;
            }
            if(fifo_write(fifo, &sample, sizeof(sample)) != sizeof(sample)) {
                break;
            }
            data->emitted++;
            data->pcm_pos++;
            continue;
        }

        if((data->limit >= 0) && (data->emitted >= data->limit)) {
            ret = 1;
            break;
        }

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

        const int packet_samples = opus_packet_get_nb_samples(
            data->packet_data, (opus_int32)data->packet_length, (opus_int32)data->rate);
        if((packet_samples <= 0) || (packet_samples > SRC_OPUS_MAX_FRAME_SIZE)) {
            continue;
        }
        if((uint32_t)packet_samples > data->pcm_capacity) {
            int16_t *pcm =
                realloc(data->pcm, (size_t)packet_samples * data->channels * sizeof(int16_t));
            if(pcm == NULL) {
                ret = -6;
                break;
            }
            data->pcm = pcm;
            data->pcm_capacity = (uint32_t)packet_samples;
        }

        const int n = opus_decode(data->decoder, data->packet_data, data->packet_length, data->pcm,
                                  packet_samples, 0);
        if(n <= 0) {
            continue;
        }

        int off = 0;
        if(data->to_skip) {
            off = (n < (int)data->to_skip) ? n : (int)data->to_skip;
            data->to_skip -= (uint32_t)off;
        }
        data->pcm_pos = (uint16_t)off;
        data->pcm_frames = (uint16_t)n;
    }

    if(ret) {
        data->active = 0;
        return true;
    }

    return !data->active;
}

static void src_destroy(void *user) {
    file_opus_src_t *data = user;
    if(data->decoder != NULL) {
        opus_decoder_destroy(data->decoder);
    }
    free(data->pcm);
    free(data);
}

audio_proc_t *audio_proc_create_src_file_opus(const char *filepath) {
    file_opus_src_t *data = malloc(sizeof(file_opus_src_t));
    if(data == NULL) {
        return NULL;
    }

    memset(data, 0, sizeof(file_opus_src_t));

    const FRESULT res = f_open(&data->file, filepath, FA_OPEN_EXISTING | FA_READ);
    if(res != FR_OK) {
        free(data);
        return NULL;
    }

    data->limit = -1;
    data->active = 1;

    audio_proc_t *proc = audio_proc_create(src_process, src_destroy, data);
    if(proc == NULL) {
        f_close(&data->file);
        free(data);
        return NULL;
    }

    return proc;
}

static int sink_write_page(file_opus_sink_t *data,
                           const uint8_t *packet,
                           uint16_t packet_length,
                           uint8_t header_type,
                           uint64_t granule_position) {
    uint8_t header[27] = {
        0,
    };
    uint8_t lacing[6];
    uint8_t segments = 0;
    uint16_t remaining = packet_length;
    uint32_t crc = 0;

    if(packet_length != 0) {
        while(remaining >= 255) {
            lacing[segments++] = 255;
            remaining -= 255;
        }
        lacing[segments++] = (uint8_t)remaining;
    }

    memcpy(header, "OggS", 4);
    header[5] = header_type;
    for(unsigned i = 0; i < 8; i++) {
        header[6 + i] = (uint8_t)(granule_position >> (i * 8));
    }
    header[14] = 'A';
    header[15] = 'U';
    header[16] = 'D';
    header[17] = '0';
    for(unsigned i = 0; i < 4; i++) {
        header[18 + i] = (uint8_t)(data->page_sequence >> (i * 8));
    }
    data->page_sequence++;
    header[26] = segments;

    for(size_t i = 0; i < sizeof(header) + segments + packet_length; i++) {
        uint8_t byte = (i < sizeof(header))              ? header[i]
                       : (i < sizeof(header) + segments) ? lacing[i - sizeof(header)]
                                                         : packet[i - sizeof(header) - segments];
        crc ^= (uint32_t)byte << 24;
        for(unsigned bit = 0; bit < 8; bit++) {
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04c11db7u) : (crc << 1);
        }
    }
    for(unsigned i = 0; i < 4; i++) {
        header[22 + i] = (uint8_t)(crc >> (i * 8));
    }

    UINT written;
    if((f_write(&data->file, header, sizeof(header), &written) != FR_OK) ||
       (written != sizeof(header))) {
        return 0;
    }
    if((segments != 0) &&
       ((f_write(&data->file, lacing, segments, &written) != FR_OK) || (written != segments))) {
        return 0;
    }
    if((packet_length != 0) && ((f_write(&data->file, packet, packet_length, &written) != FR_OK) ||
                                (written != packet_length))) {
        return 0;
    }
    return 1;
}

static int sink_encode_frame(file_opus_sink_t *data, uint16_t real_samples) {
    const int packet_length =
        opus_encode(data->encoder, data->pcm, SINK_OPUS_FRAME, data->packet, sizeof(data->packet));
    if((packet_length <= 0) ||
       (!sink_write_page(data, data->packet, (uint16_t)packet_length, 0,
                         data->granule_position + (uint64_t)real_samples * 6u))) {
        data->failed = 1;
        return 0;
    }
    data->granule_position += (uint64_t)real_samples * 6u;
    return 1;
}

static bool sink_process(void *user) {
    file_opus_sink_t *data = user;
    fifo_t *fifo = audio_dev_get_fifo(AUDIO_DEV_IN);

    while(fifo_size(fifo) >= sizeof(int16_t)) {
        if(!fifo_read(fifo, &data->pcm[data->pcm_count], sizeof(int16_t))) {
            break;
        }
        data->pcm_count++;
        if(data->pcm_count == SINK_OPUS_FRAME) {
            if(!sink_encode_frame(data, SINK_OPUS_FRAME)) {
                return false;
            }
            data->pcm_count = 0;
        }
    }
    return false;
}

static void sink_destroy(void *user) {
    file_opus_sink_t *data = user;
    if((data->pcm_count != 0) && (data->failed == 0)) {
        const uint16_t real_samples = data->pcm_count;
        memset(data->pcm + data->pcm_count, 0,
               (SINK_OPUS_FRAME - data->pcm_count) * sizeof(data->pcm[0]));
        sink_encode_frame(data, real_samples);
    }
    if(data->failed == 0) {
        sink_write_page(data, NULL, 0, 0x04, data->granule_position);
    }
    f_close(&data->file);
    opus_encoder_destroy(data->encoder);
    free(data);
}

audio_proc_t *audio_proc_create_sink_file_opus(const char *filepath) {
    file_opus_sink_t *data = calloc(1, sizeof(*data));
    if(data == NULL) {
        return NULL;
    }

    if(f_open(&data->file, filepath, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
        free(data);
        return NULL;
    }

    data->encoder =
        opus_encoder_create(SINK_OPUS_RATE, SINK_OPUS_CHANNELS, SINK_OPUS_APPLICATION, NULL);
    opus_int32 lookahead = 0;
    if((data->encoder == NULL) || (opus_encoder_ctl(data->encoder, OPUS_RESET_STATE) != OPUS_OK) ||
       (opus_encoder_ctl(data->encoder, OPUS_GET_LOOKAHEAD(&lookahead)) != OPUS_OK) ||
       (lookahead < 0) || ((lookahead * 6) > UINT16_MAX)) {
        if(data->encoder != NULL) {
            opus_encoder_destroy(data->encoder);
        }
        f_close(&data->file);
        free(data);
        return NULL;
    }
    data->pre_skip = (uint16_t)(lookahead * 6);
    data->granule_position = data->pre_skip;

    const uint8_t head[] = {
        'O',
        'p',
        'u',
        's',
        'H',
        'e',
        'a',
        'd',
        1,
        SINK_OPUS_CHANNELS,
        (uint8_t)data->pre_skip,
        (uint8_t)(data->pre_skip >> 8),
        0x40,
        0x1f,
        0,
        0,
        0,
        0,
        0,
    };
    const uint8_t tags[] = {
        'O', 'p', 'u', 's', 'T', 'a', 'g', 's', 7, 0, 0, 0,
        'l', 'w', 'i', 'p', 'f', 's', '0', 0,   0, 0, 0,
    };
    if((!sink_write_page(data, head, sizeof(head), 0x02, 0)) ||
       (!sink_write_page(data, tags, sizeof(tags), 0, 0))) {
        opus_encoder_destroy(data->encoder);
        f_close(&data->file);
        free(data);
        return NULL;
    }

    audio_proc_t *proc = audio_proc_create(sink_process, sink_destroy, data);
    if(proc == NULL) {
        opus_encoder_destroy(data->encoder);
        f_close(&data->file);
        free(data);
        return NULL;
    }

    audio_dev_set_rate(AUDIO_DEV_IN, AUDIO_RATE_8);
    return proc;
}
