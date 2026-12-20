#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <ff.h>

#include "audio.h"

#define SINK_FREQUENCY     48000
#define SINK_CHANNELS      1
#define SINK_BITS          16
#define SINK_WRITE_SAMPLES 512

typedef struct {
    FIL file;
    uint16_t channels;
    uint32_t size;
} file_wav_t;

static bool src_process(void *data) {
    file_wav_t *wav = data;
    UINT br;
    FRESULT res;
    while(!audio_dev_is_half_full(AUDIO_DEV_OUT)) {
        if(wav->channels == 1) {
            int16_t sample;
            res = f_read(&wav->file, &sample, sizeof(sample), &br);
            if((res != FR_OK) || (br != sizeof(sample))) {
                return false;
            }
            wav->size -= br;
            fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), &sample, sizeof(sample));
        } else if(wav->channels == 2) {
            uint8_t sample[4];
            res = f_read(&wav->file, sample, sizeof(sample), &br);
            if((res != FR_OK) || (br != sizeof(sample))) {
                return false;
            }
            wav->size -= br;
            const int16_t l = (((int16_t)sample[1]) << 8) | (((int16_t)sample[0]));
            const int16_t r = (((int16_t)sample[3]) << 8) | (((int16_t)sample[2]));
            const int16_t mono = (l + r) / 2;
            fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), &mono, sizeof(mono));
        }
        if(wav->size == 0) {
            break;
        }
    }
    return (wav->size == 0);
}

static void src_destroy(void *data) {
    file_wav_t *wav = data;
    f_close(&wav->file);
    free(wav);
}

audio_proc_t *audio_proc_create_src_file_wav(const char *filepath) {
    file_wav_t *data = malloc(sizeof(file_wav_t));
    if(data == NULL) {
        return NULL;
    }

    UINT br;
    FRESULT res;

    res = f_open(&data->file, filepath, FA_OPEN_EXISTING | FA_READ);
    if(res != FR_OK) {
        free(data);
        return NULL;
    }

    uint8_t master_riff_chunk[12];
    res = f_read(&data->file, master_riff_chunk, sizeof(master_riff_chunk), &br);
    if((res != FR_OK) || (br != sizeof(master_riff_chunk)) ||
       (memcmp(&master_riff_chunk[0], "RIFF", 4) != 0) ||
       (memcmp(&master_riff_chunk[8], "WAVE", 4) != 0)) {
        free(data);
        return NULL;
    }

    audio_rate_t rate = AUDIO_RATE_NONE;
    bool fmt_found = false;
    while(1) {
        uint8_t id[4];
        uint32_t size;
        res = f_read(&data->file, id, sizeof(id), &br);
        if((res != FR_OK) || (br != sizeof(id))) {
            free(data);
            return NULL;
        }
        res = f_read(&data->file, &size, sizeof(size), &br);
        if((res != FR_OK) || (br != sizeof(size))) {
            free(data);
            return NULL;
        }

        if(memcmp(id, "fmt ", sizeof(id)) == 0) {
            uint8_t chunk[16];
            if(size < sizeof(chunk)) {
                free(data);
                return NULL;
            }
            res = f_read(&data->file, chunk, sizeof(chunk), &br);
            if((res != FR_OK) || (br != sizeof(chunk))) {
                free(data);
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
                free(data);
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
                free(data);
                return NULL;
            }
            data->size = size;
            break;
        }

        res = f_lseek(&data->file, f_tell(&data->file) + size + (size & 1));
        if(res != FR_OK) {
            free(data);
            return NULL;
        }
    }

    audio_proc_t *proc = audio_proc_create(src_process, src_destroy, data);
    if(proc == NULL) {
        free(data);
        return NULL;
    }

    audio_dev_set_rate(AUDIO_DEV_OUT, rate);

    return proc;
}

static bool sink_process(void *user) {
    file_wav_t *data = user;

    UINT br;
    int16_t buffer[SINK_WRITE_SAMPLES];

    while(fifo_size(audio_dev_get_fifo(AUDIO_DEV_IN)) > sizeof(buffer)) {
        fifo_read(audio_dev_get_fifo(AUDIO_DEV_IN), buffer, sizeof(buffer));

        f_write(&data->file, buffer, sizeof(buffer), &br);

        data->size += sizeof(buffer);
    }

    return false;
}

static void sink_destroy(void *user) {
    file_wav_t *data = user;

    UINT br;

    f_lseek(&data->file, 4);
    const uint32_t FileSize = data->size + 44 - 8;
    f_write(&data->file, &FileSize, sizeof(FileSize), &br);

    f_lseek(&data->file, 40);
    f_write(&data->file, &data->size, sizeof(data->size), &br);

    f_close(&data->file);
    free(data);
}

audio_proc_t *audio_proc_create_sink_file_wav(const char *filepath) {
    file_wav_t *data = malloc(sizeof(file_wav_t));
    if(data == NULL) {
        return NULL;
    }

    data->size = 0;

    UINT br;
    FRESULT res;

    res = f_open(&data->file, filepath, FA_CREATE_ALWAYS | FA_WRITE);
    if(res != FR_OK) {
        free(data);
        return NULL;
    }

    const uint32_t Frequency = SINK_FREQUENCY;
    const uint16_t NbrChannels = SINK_CHANNELS;
    const uint16_t BitsPerSample = SINK_BITS;

    f_write(&data->file, "RIFF", 4, &br);
    const uint32_t FileSize = data->size + 44 - 8;
    f_write(&data->file, &FileSize, sizeof(FileSize), &br);
    f_write(&data->file, "WAVE", 4, &br);

    // [Chunk describing the data format]
    f_write(&data->file, "fmt ", 4, &br);
    const uint32_t BlocSize = 24 - 8;
    f_write(&data->file, &BlocSize, sizeof(BlocSize), &br);
    const uint16_t AudioFormat = 1;
    f_write(&data->file, &AudioFormat, sizeof(AudioFormat), &br);
    f_write(&data->file, &NbrChannels, sizeof(NbrChannels), &br);
    f_write(&data->file, &Frequency, sizeof(Frequency), &br);
    const uint16_t BytePerBloc = NbrChannels * BitsPerSample / 8;
    const uint32_t BytePerSec = Frequency * BytePerBloc;
    f_write(&data->file, &BytePerSec, sizeof(BytePerSec), &br);
    f_write(&data->file, &BytePerBloc, sizeof(BytePerBloc), &br);
    f_write(&data->file, &BitsPerSample, sizeof(BitsPerSample), &br);

    // [Chunk containing the sampled data]
    f_write(&data->file, "data", 4, &br);
    f_write(&data->file, &data->size, sizeof(data->size), &br);

    audio_proc_t *proc = audio_proc_create(sink_process, sink_destroy, data);
    if(proc == NULL) {
        f_close(&data->file);
        free(data);
        return NULL;
    }

    audio_dev_set_rate(AUDIO_DEV_IN, AUDIO_RATE_48);

    return proc;
}
