#include <string.h>

#include <stm32f4xx_hal.h>

#include <ftp_server.h>
#include <lwip/apps/lwiperf.h>
#include <lwip/init.h>
#include <lwip/sys.h>
#include <lwip/tcp.h>
#include <lwip/timeouts.h>
#include <netif/etharp.h>
#include <netif/ppp/ppp.h>
#include <netif/ppp/pppos.h>
#include <rtp_udp.h>

#include <ff.h>
#include <mad.h>
#include <opus.h>

#include "fifo.h"
#include "ftp_fs.h"
#include "timer.h"

#define MP3_INPUT_SIZE 4096

#define OPUS_PAYLOAD_TYPE      96
#define OPUS_PACKET_QUEUE_SIZE 3
#define OPUS_MAX_PACKET_SIZE   512
#define OPUS_RATE              8000
// #define OPUS_RATE 48000
#define OPUS_CHANNELS 1
// #define OPUS_CHANNELS            2
#define OPUS_MAX_FRAME_SAMPLES    960
#define OPUS_DECODER_MEMORY_SIZE  27064
#define OPUS_ENCODER_MEMORY_SIZE  (24 * 1024)
#define OPUS_ENCODER_PACKET_BYTES 512
#define OPUS_ENCODER_PCM_SAMPLES  160

#define I2S_TX_SAMPLES_HALF 1024
#define I2S_RX_SAMPLES_HALF 1024

#define PDM2PCM_CIC_ORDER  3
#define PDM2PCM_DECIMATION (32 * 6)
#define PDM2PCM_FIR_TAPS   (sizeof(fir_coefficients) / sizeof(fir_coefficients[0]))
#define PDM2PCM_FIR_GAIN   INT16_MAX

static const int16_t fir_coefficients[] = {
    +0,   +3,    +1,    -7,    -9,     +9,     +25,    +0,    -46,   -31,   +57,  +89,   -33,
    -160, -51,   +209,  +207,  -176,   -408,   +0,     +582,  +359,  -607,  -892, +322,  +1523,
    +493, -2130, -2379, +2570, +10038, +13652, +10038, +2570, -2379, -2130, +493, +1523, +322,
    -892, -607,  +359,  +582,  +0,     -408,   -176,   +207,  +209,  -51,   -160, -33,   +89,
    +57,  -31,   -46,   +0,    +25,    +9,     -9,     -7,    +1,    +3,    +0,
};

typedef struct {
    int64_t integrators[PDM2PCM_CIC_ORDER];
    int64_t combs[PDM2PCM_CIC_ORDER];
    uint32_t decimation;
    int64_t gain;
    int16_t fir[PDM2PCM_FIR_TAPS];
    uint32_t fir_index;
} pdm2pcm_t;

static pdm2pcm_t pdm2pcm;

static int16_t i2s_tx_buffer[2 * I2S_TX_SAMPLES_HALF];
static fifo_t i2s_tx_fifo;
static volatile uint8_t i2s_tx_flag = 0;

static uint16_t i2s_rx_buffer[2 * I2S_RX_SAMPLES_HALF];
static fifo_t i2s_rx_fifo;
static volatile uint8_t i2s_rx_flag = 0;

extern I2C_HandleTypeDef hi2c1;
extern I2S_HandleTypeDef hi2s2;
extern I2S_HandleTypeDef hi2s3;
extern UART_HandleTypeDef huart2;

void SystemClock_Config();
void PeriphCommonClock_Config();
void MX_DMA_Init();
void MX_GPIO_Init();
void MX_I2C1_Init();
void MX_I2S2_Init();
void MX_I2S3_Init();
void MX_SPI1_Init();
void MX_TIM9_Init();
void MX_USART2_UART_Init();

// static uint8_t fs_work[FF_MAX_SS] __attribute__((aligned(4)));

typedef struct {
    uint16_t length;
    uint8_t data[OPUS_MAX_PACKET_SIZE];
} opus_packet_t;

static opus_packet_t opus_packets[OPUS_PACKET_QUEUE_SIZE];
static volatile uint8_t opus_packet_head;
static volatile uint8_t opus_packet_tail;
static uint64_t opus_decoder_memory[OPUS_DECODER_MEMORY_SIZE / sizeof(uint64_t)]
    __attribute__((aligned(8), used));
static OpusDecoder *opus_decoder = (OpusDecoder *)opus_decoder_memory;
static int16_t opus_buffer[OPUS_CHANNELS * OPUS_MAX_FRAME_SAMPLES];

static int16_t opus_encoder_pcm[OPUS_ENCODER_PCM_SAMPLES];
static uint32_t opus_encoder_pcm_length;
static uint8_t opus_encoder_packet[OPUS_ENCODER_PACKET_BYTES];
static uint64_t opus_encoder_memory[OPUS_ENCODER_MEMORY_SIZE / sizeof(uint64_t)]
    __attribute__((aligned(8), used));
static OpusEncoder *opus_encoder = (OpusEncoder *)opus_encoder_memory;
static struct rtp_pcb rtp_tx;
static uint32_t rtp_timestamp;
static uint16_t rtp_sequence_number;

static struct mad_stream mp3_stream;
static struct mad_frame mp3_frame;
static struct mad_synth mp3_synth;

typedef struct {
    uint16_t channels;
    uint32_t sample_rate;
    uint16_t bits;
    uint32_t data_size;
} wav_info_t;

static wav_info_t wav_info;
static FIL wav_file;

typedef struct {
    FIL *file;
    uint8_t input[MP3_INPUT_SIZE + MAD_BUFFER_GUARD];
    uint16_t pcm_frames;
    uint16_t pcm_pos;
    uint8_t eof;
    uint8_t guard_added;
    uint8_t finished;
} mp3_info_t;

static mp3_info_t mp3_info;

typedef struct {
    FIL fil;
    int64_t emitted;
    int64_t limit;
    opus_packet_t *pkt;
    uint32_t to_skip;
    uint32_t pre_skip;
    uint32_t input_rate;
    int file_channels;
    uint8_t stage;
    uint8_t nseg;
    uint8_t seg_idx;
    uint8_t active;
    uint8_t lace[255];
} opus_info_t;

static opus_info_t opus_info;

typedef struct {
    UART_HandleTypeDef *huart;
    fifo_t fifo_tx;
    fifo_t fifo_rx;
    timer_t timeout_tx;
    timer_t timeout_rx;
    uint8_t dma_tx_buffer[4096];
    uint8_t dma_rx_buffer[4096];
    volatile uint8_t dma_tx_ready;
    volatile uint32_t dma_rx_pos;
} uart_t;

static uart_t uart2;

static void uart_send(uart_t *uart) {
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();

    if(uart->dma_tx_ready) {
        const uint32_t len =
            fifo_read(&uart->fifo_tx, uart->dma_tx_buffer, sizeof(uart->dma_tx_buffer));
        if(len > 0) {
            uart->dma_tx_ready = 0;
            HAL_UART_Transmit_DMA(uart->huart, uart->dma_tx_buffer, len);
        }
    }

    __set_PRIMASK(primask);
}

static void uart_recv(uart_t *uart) {
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();

    const uint32_t pos = sizeof(uart->dma_rx_buffer) - __HAL_DMA_GET_COUNTER(uart->huart->hdmarx);

    if(pos != uart->dma_rx_pos) {
        if(pos > uart->dma_rx_pos) {
            fifo_write(&uart->fifo_rx, &uart->dma_rx_buffer[uart->dma_rx_pos],
                       pos - uart->dma_rx_pos);
        } else {
            fifo_write(&uart->fifo_rx, &uart->dma_rx_buffer[uart->dma_rx_pos],
                       sizeof(uart->dma_rx_buffer) - uart->dma_rx_pos);
            if(pos > 0) {
                fifo_write(&uart->fifo_rx, uart->dma_rx_buffer, pos);
            }
        }
        uart->dma_rx_pos = pos;
    }

    __set_PRIMASK(primask);
}

void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart) {
    if(huart == uart2.huart) {
        uart2.dma_tx_ready = 1;
    }
}

void HAL_UART_RxHalfCpltCallback(UART_HandleTypeDef *huart) {
    if(huart == uart2.huart) {
        timer_restart(&uart2.timeout_rx);
        uart_recv(&uart2);
    }
}

void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart) {
    if(huart == uart2.huart) {
        timer_restart(&uart2.timeout_rx);
        uart_recv(&uart2);
    }
}

static void uart_link(ppp_pcb *pcb, int err_code, void *ctx) {
    (void)pcb;
    (void)ctx;

    if(err_code == PPPERR_NONE) {
        lwiperf_start_tcp_server_default(NULL, NULL);
    }
}

static uint32_t uart_output(ppp_pcb *pcb, const void *data, uint32_t data_size, void *ctx) {
    (void)pcb;

    uart_t *uart = ctx;

    const uint8_t *buffer = data;
    uint32_t n;
    uint32_t total = 0;
    while(total < data_size) {
        n = fifo_write(&uart->fifo_tx, &buffer[total], data_size - total);
        if(n < (data_size - total)) {
            timer_restart(&uart->timeout_tx);
            uart_send(uart);
        }
        total += n;
    }
    return data_size;
}

static void uart_init(uart_t *uart, UART_HandleTypeDef *huart) {
    uart->huart = huart;
    uart->dma_tx_ready = 1;
    uart->dma_rx_pos = 0;
    fifo_init(&uart->fifo_tx);
    fifo_init(&uart->fifo_rx);
    timer_init(&uart->timeout_tx, 10);
    timer_init(&uart->timeout_rx, 10);
    HAL_UART_Receive_DMA(uart->huart, uart->dma_rx_buffer, sizeof(uart->dma_rx_buffer));
}

static void uart_loop(uart_t *uart, ppp_pcb *ppp) {
    if(timer_timeout(&uart->timeout_tx)) {
        timer_reset(&uart->timeout_tx);
        uart_send(uart);
    }

    if(timer_timeout(&uart->timeout_rx)) {
        timer_reset(&uart->timeout_rx);
        uart_recv(uart);
    }

    uint8_t buffer_rx[128];
    const uint32_t buffer_len = fifo_read(&uart->fifo_rx, buffer_rx, sizeof(buffer_rx));
    if(buffer_len > 0) {
        pppos_input(ppp, buffer_rx, buffer_len);
    }
}

static void rtp_recv(void *arg,
                     struct rtp_pcb *pcb,
                     const struct rtp_packet *packet,
                     const ip_addr_t *addr,
                     u16_t port) {
    (void)arg;
    (void)pcb;
    (void)addr;
    (void)port;

    if((packet->payload_type != OPUS_PAYLOAD_TYPE) || (packet->payload_length == 0) ||
       (packet->payload_length > OPUS_MAX_PACKET_SIZE)) {
        return;
    }

    uint8_t head = opus_packet_head;
    uint8_t next = (uint8_t)((head + 1U) % OPUS_PACKET_QUEUE_SIZE);
    if(next == opus_packet_tail) {
        return;
    }

    opus_packets[head].length = packet->payload_length;
    memcpy(opus_packets[head].data, packet->payload, packet->payload_length);
    opus_packet_head = next;
}

static void opus_process_packet() {
    uint8_t tail = opus_packet_tail;
    if(tail == opus_packet_head) {
        return;
    }

    opus_packet_t *packet = &opus_packets[tail];

    const int frames = opus_decode(opus_decoder, packet->data, packet->length, opus_buffer,
                                   OPUS_MAX_FRAME_SAMPLES, 0);

    opus_packet_tail = (uint8_t)((tail + 1U) % OPUS_PACKET_QUEUE_SIZE);

    if((frames > 0) && (frames <= OPUS_MAX_FRAME_SAMPLES)) {
        fifo_write(&i2s_tx_fifo, (uint8_t *)opus_buffer, OPUS_CHANNELS * frames * sizeof(int16_t));
    }
}

static void opus_process_sending() {
    while(fifo_size(&i2s_rx_fifo) > I2S_RX_SAMPLES_HALF) {
        int16_t pcm;
        while((opus_encoder_pcm_length < OPUS_ENCODER_PCM_SAMPLES) &&
              fifo_read(&i2s_rx_fifo, &pcm, sizeof(pcm))) {
            opus_encoder_pcm[opus_encoder_pcm_length] = pcm;
            opus_encoder_pcm_length++;
        }

        if(opus_encoder_pcm_length >= OPUS_ENCODER_PCM_SAMPLES) {
            opus_encoder_pcm_length = 0;

            const int packet_length =
                opus_encode(opus_encoder, opus_encoder_pcm, OPUS_ENCODER_PCM_SAMPLES,
                            opus_encoder_packet, OPUS_ENCODER_PACKET_BYTES);

            if(packet_length > 0) {
                const struct rtp_packet_info info = {
                    .payload_type = OPUS_PAYLOAD_TYPE,
                    .timestamp = rtp_timestamp,
                    .sequence_number = rtp_sequence_number,
                    .ssrc = 0xDEADBEEF,
                };
                rtp_send(&rtp_tx, &info, opus_encoder_packet, packet_length, 0);
                rtp_sequence_number++;
                rtp_timestamp += OPUS_ENCODER_PCM_SAMPLES;
            }
        }
    }
}

static void cs43l22_write(uint8_t reg, uint8_t value) {
    HAL_I2C_Mem_Write(&hi2c1, 0x94, reg, 1, &value, sizeof(value), HAL_MAX_DELAY);
}

static void cs43l22_init() {
    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_4, GPIO_PIN_SET);

    cs43l22_write(0x04, 0xaf);
    cs43l22_write(0x06, 0x07);
    cs43l22_write(0x02, 0x9e);
}

void HAL_I2S_TxHalfCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s3) {
        i2s_tx_flag |= 0x01;
    }
}

void HAL_I2S_TxCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s3) {
        i2s_tx_flag |= 0x02;
    }
}

void HAL_I2S_RxHalfCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s2) {
        i2s_rx_flag |= 0x01;
    }
}

void HAL_I2S_RxCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s2) {
        i2s_rx_flag |= 0x02;
    }
}

static void i2s_tx_start(const uint32_t rate_hz) {
    uint32_t plli2s_n;

    switch(rate_hz) {
        case I2S_AUDIOFREQ_8K: {
            plli2s_n = 205;
        } break;
        case I2S_AUDIOFREQ_44K: {
            plli2s_n = 203;
        } break;
        case I2S_AUDIOFREQ_48K: {
            plli2s_n = 197;
        } break;
        default: {
            return;
        } break;
    }

    HAL_I2S_DMAStop(&hi2s3);

    RCC_PeriphCLKInitTypeDef clk = {0};
    clk.PeriphClockSelection = RCC_PERIPHCLK_I2S;
    clk.PLLI2S.PLLI2SM = 4;
    clk.PLLI2S.PLLI2SN = plli2s_n;
    clk.PLLI2S.PLLI2SR = 4;
    HAL_RCCEx_PeriphCLKConfig(&clk);

    hi2s3.Init.AudioFreq = rate_hz;
    HAL_I2S_Init(&hi2s3);
    i2s_tx_flag = 0;
    HAL_I2S_Transmit_DMA(&hi2s3, (uint16_t *)i2s_tx_buffer, 2 * I2S_TX_SAMPLES_HALF);
}

static void i2s_tx_process() {
    if(i2s_tx_flag & 0x01) {
        i2s_tx_flag &= ~0x01;
        for(uint32_t i = 0; i < I2S_TX_SAMPLES_HALF; i += 2) {
            int16_t sample;
            if(fifo_read(&i2s_tx_fifo, (uint8_t *)&sample, sizeof(sample))) {
                i2s_tx_buffer[i + 0] = sample;
                i2s_tx_buffer[i + 1] = sample;
            } else {
                i2s_tx_buffer[i + 0] = 0;
                i2s_tx_buffer[i + 1] = 0;
            }
        }
    }
    if(i2s_tx_flag & 0x02) {
        i2s_tx_flag &= ~0x02;
        for(uint32_t i = 0; i < I2S_TX_SAMPLES_HALF; i += 2) {
            int16_t sample;
            if(fifo_read(&i2s_tx_fifo, (uint8_t *)&sample, sizeof(sample))) {
                i2s_tx_buffer[I2S_TX_SAMPLES_HALF + i + 0] = sample;
                i2s_tx_buffer[I2S_TX_SAMPLES_HALF + i + 1] = sample;
            } else {
                i2s_tx_buffer[I2S_TX_SAMPLES_HALF + i + 0] = 0;
                i2s_tx_buffer[I2S_TX_SAMPLES_HALF + i + 1] = 0;
            }
        }
    }
}

static void i2s_rx_start(const uint32_t rate_hz) {
    HAL_I2S_DMAStop(&hi2s2);

    hi2s2.Init.AudioFreq = rate_hz;
    HAL_I2S_Init(&hi2s2);
    i2s_rx_flag = 0;
    HAL_I2S_Receive_DMA(&hi2s2, i2s_rx_buffer, 2 * I2S_RX_SAMPLES_HALF);
}

static void pdm2pcm_init(pdm2pcm_t *state) {
    state->decimation = 0;
    state->gain = 1;
    for(uint32_t i = 0; i < PDM2PCM_CIC_ORDER; i++) {
        state->integrators[i] = 0;
        state->combs[i] = 0;
        state->gain *= PDM2PCM_DECIMATION;
    }
    state->fir_index = 0;
    for(uint32_t i = 0; i < PDM2PCM_FIR_TAPS; i++) {
        state->fir[i] = 0;
    }
}

static void pdm2pcm_process(pdm2pcm_t *state, const uint16_t *pdm_buffer, const uint32_t pdm_len) {
    for(uint32_t pdm = 0; pdm < pdm_len; pdm++) {
        for(uint32_t bit = 0; bit < 16; bit++) {
            const int16_t pdm_sample = (pdm_buffer[pdm] & (1U << (15 - bit))) ? 1 : -1;

            for(uint32_t i = 0; i < PDM2PCM_CIC_ORDER; i++) {
                const int64_t input = (i == 0) ? pdm_sample : state->integrators[i - 1];
                state->integrators[i] += input;
            }

            state->decimation++;

            if(state->decimation >= PDM2PCM_DECIMATION) {
                state->decimation = 0;

                int64_t comb_output[PDM2PCM_CIC_ORDER];
                for(uint32_t i = 0; i < PDM2PCM_CIC_ORDER; i++) {
                    const int64_t input =
                        (i == 0) ? state->integrators[PDM2PCM_CIC_ORDER - 1] : comb_output[i - 1];

                    comb_output[i] = input - state->combs[i];
                    state->combs[i] = input;
                }

                const int64_t raw = comb_output[PDM2PCM_CIC_ORDER - 1];
                int64_t pcm_value = ((raw * INT16_MAX) / state->gain);
                if(pcm_value > INT16_MAX) {
                    pcm_value = INT16_MAX;
                }
                if(pcm_value < INT16_MIN) {
                    pcm_value = INT16_MIN;
                }

                const int16_t pcm_sample = pcm_value;
                fifo_write(&i2s_rx_fifo, &pcm_sample, sizeof(pcm_sample));

                /*state->fir[state->fir_index] = pcm_value;

                int64_t accumulator = 0;
                for(uint32_t i = 0; i < PDM2PCM_FIR_TAPS; i++) {
                    const uint32_t index =
                        (state->fir_index + PDM2PCM_FIR_TAPS - i) % PDM2PCM_FIR_TAPS;
                    accumulator += ((int32_t)state->fir[index] * fir_coefficients[i]);
                }

                state->fir_index++;
                if(state->fir_index >= PDM2PCM_FIR_TAPS) {
                    state->fir_index = 0;
                }

                int64_t output = accumulator / PDM2PCM_FIR_GAIN;
                if(output > INT16_MAX) {
                    output = INT16_MAX;
                }
                if(output < INT16_MIN) {
                    output = INT16_MIN;
                }

                const int16_t pcm_sample = output;
                fifo_write(&i2s_rx_fifo, &pcm_sample, sizeof(pcm_sample));*/
            }
        }
    }
}

static void i2s_rx_process() {
    if(i2s_rx_flag & 0x01) {
        i2s_rx_flag &= ~0x01;
        pdm2pcm_process(&pdm2pcm, &i2s_rx_buffer[0], I2S_RX_SAMPLES_HALF);
    }
    if(i2s_rx_flag & 0x02) {
        i2s_rx_flag &= ~0x02;
        pdm2pcm_process(&pdm2pcm, &i2s_rx_buffer[I2S_RX_SAMPLES_HALF], I2S_RX_SAMPLES_HALF);
    }
}

static int wav_rd32(FIL *f, uint32_t *v) {
    UINT br;
    return f_read(f, v, 4, &br) == FR_OK && br == 4;
}

static FRESULT wav_open(const char *path) {
    UINT br;
    uint8_t hdr[12];
    FRESULT res = f_open(&wav_file, path, FA_OPEN_EXISTING | FA_READ);
    if(res != FR_OK) {
        return res;
    }

    if((f_read(&wav_file, hdr, 12, &br) != FR_OK) || (br != 12) || memcmp(hdr, "RIFF", 4) ||
       memcmp(hdr + 8, "WAVE", 4)) {
        return FR_INVALID_OBJECT;
    }

    int have_fmt = 0;
    while(1) {
        uint8_t id[4];
        uint32_t size;
        if((f_read(&wav_file, id, 4, &br) != FR_OK) || (br != 4)) {
            return FR_INVALID_OBJECT;
        }
        if(!wav_rd32(&wav_file, &size)) {
            return FR_INVALID_OBJECT;
        }

        if(!memcmp(id, "fmt ", 4)) {
            uint8_t fmt[16];
            if((size < 16) || (f_read(&wav_file, fmt, 16, &br) != FR_OK) || (br != 16)) {
                return FR_INVALID_OBJECT;
            }
            uint16_t tag = fmt[0] | (fmt[1] << 8);
            wav_info.channels = fmt[2] | (fmt[3] << 8);
            wav_info.sample_rate =
                fmt[4] | (fmt[5] << 8) | (fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            wav_info.bits = fmt[14] | (fmt[15] << 8);
            if(tag != 1) {
                return FR_INVALID_OBJECT;
            }
            have_fmt = 1;
            f_lseek(&wav_file, f_tell(&wav_file) + (size - 16) + (size & 1));
        } else if(!memcmp(id, "data", 4)) {
            if(!have_fmt) {
                return FR_INVALID_OBJECT;
            }
            wav_info.data_size = size;
            return FR_OK;
        } else {
            f_lseek(&wav_file, f_tell(&wav_file) + size + (size & 1));
        }
    }
}

static void wav_process() {
    UINT br;
    while(fifo_size(&i2s_tx_fifo) < (2 * I2S_TX_SAMPLES_HALF)) {
        if((wav_info.bits == 16) && (wav_info.channels == 2)) {
            int16_t l;
            int16_t r;
            f_read(&wav_file, &l, sizeof(l), &br);
            f_read(&wav_file, &r, sizeof(r), &br);
            const int16_t mono = (l + r) / 2;
            fifo_write(&i2s_tx_fifo, &mono, sizeof(mono));
        } else {
            uint8_t tmp[256];
            uint32_t bytes_per_sample = wav_info.bits / 8;
            UINT want = bytes_per_sample * wav_info.channels;
            f_read(&wav_file, tmp, want, &br);
            uint32_t n = br / (bytes_per_sample * wav_info.channels);
            for(uint32_t i = 0; i < n; i++) {
                int16_t l;
                int16_t r;
                if(wav_info.bits == 8) {
                    l = ((int)tmp[i * wav_info.channels] - 128) << 8;
                    r = (wav_info.channels == 2) ? ((int)tmp[i * 2 + 1] - 128) << 8 : l;
                } else {
                    l = r = (int16_t)(tmp[i * 2] | (tmp[i * 2 + 1] << 8));
                }
                const int16_t mono = (l + r) / 2;
                fifo_write(&i2s_tx_fifo, &mono, sizeof(mono));
            }
        }
    }
}

static FRESULT mp3_open(FIL *f, const char *path, mp3_info_t *m) {
    FRESULT res = f_open(f, path, FA_OPEN_EXISTING | FA_READ);
    if(res != FR_OK) {
        return res;
    }

    memset(m, 0, sizeof(*m));
    m->file = f;
    return FR_OK;
}

static int mp3_refill(mp3_info_t *m) {
    const uint8_t *next = mp3_stream.next_frame;
    unsigned int leftover = 0;
    UINT br = 0;

    if(mp3_stream.buffer && next && (next <= mp3_stream.bufend)) {
        leftover = (unsigned int)(mp3_stream.bufend - next);
        memmove(m->input, next, leftover);
    }

    if(!m->eof && (leftover < MP3_INPUT_SIZE)) {
        if(f_read(m->file, m->input + leftover, MP3_INPUT_SIZE - leftover, &br) != FR_OK) {
            m->finished = 1;
            return 0;
        }
        if(br == 0) {
            m->eof = 1;
        }
    }

    unsigned int length = leftover + br;
    if(m->eof && !m->guard_added) {
        memset(m->input + length, 0, MAD_BUFFER_GUARD);
        length += MAD_BUFFER_GUARD;
        m->guard_added = 1;
    }
    if(length == 0) {
        m->finished = 1;
        return 0;
    }

    mad_stream_buffer(&mp3_stream, m->input, length);
    return 1;
}

static int16_t mp3_to_s16(mad_fixed_t sample) {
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

static int mp3_decode_frame(mp3_info_t *m) {
    while(!m->finished) {
        if(mp3_stream.buffer == NULL) {
            if(!mp3_refill(m)) {
                return 0;
            }
        }
        if(mad_frame_decode(&mp3_frame, &mp3_stream) == 0) {
            mad_synth_frame(&mp3_synth, &mp3_frame);
            struct mad_pcm *pcm = &mp3_synth.pcm;
            m->pcm_frames = pcm->length;
            m->pcm_pos = 0;
            return m->pcm_frames != 0;
        }
        if(mp3_stream.error == MAD_ERROR_BUFLEN) {
            if(!mp3_refill(m)) {
                return 0;
            }
        } else {
            if(mp3_stream.error == MAD_ERROR_NOMEM) {
                m->finished = 1;
                return 0;
            }
            if(mp3_stream.this_frame && mp3_stream.next_frame <= mp3_stream.this_frame) {
                if(mp3_stream.this_frame + 1 >= mp3_stream.bufend) {
                    if(!mp3_refill(m)) {
                        return 0;
                    }
                } else {
                    mp3_stream.next_frame = mp3_stream.this_frame + 1;
                }
            }
            mp3_stream.error = MAD_ERROR_NONE;
        }
    }
    return 0;
}

static int mp3_process(mp3_info_t *m) {
    while(fifo_size(&i2s_tx_fifo) < (2 * I2S_TX_SAMPLES_HALF)) {
        if(m->pcm_pos >= m->pcm_frames) {
            if(!mp3_decode_frame(m)) {
                break;
            }
        }

        struct mad_pcm *pcm = &mp3_synth.pcm;
        const int16_t l = mp3_to_s16(pcm->samples[0][m->pcm_pos]);
        const int16_t r = (pcm->channels == 2) ? mp3_to_s16(pcm->samples[1][m->pcm_pos]) : l;
        const int16_t mono = (l + r) / 2;
        fifo_write(&i2s_tx_fifo, &mono, sizeof(mono));
        m->pcm_pos += 1;
    }
    return !m->finished;
}

static int opus_next_page(opus_info_t *i) {
    uint8_t hdr[27];
    int64_t granule = 0;
    UINT br;

    if(f_read(&i->fil, hdr, sizeof(hdr), &br) != FR_OK) {
        return -2;
    }
    if(br != sizeof(hdr)) {
        return 1;
    }
    if(memcmp(hdr, "OggS", 4) != 0 || hdr[4] != 0) {
        return -2;
    }

    for(int k = 7; k >= 0; k--) {
        granule = (granule << 8) | hdr[6 + k];
    }

    i->nseg = hdr[26];
    i->seg_idx = 0;
    if(f_read(&i->fil, i->lace, i->nseg, &br) != FR_OK || br != i->nseg) {
        return -2;
    }

    if((hdr[5] & 0x04) && granule >= (int64_t)i->pre_skip) {
        i->limit = ((granule - (int64_t)i->pre_skip) * OPUS_RATE) / 48000;
    }

    return 0;
}

static int opus_next_packet(opus_info_t *i, int discard) {
    i->pkt->length = 0;

    for(;;) {
        uint8_t l;
        UINT br;
        int ret;

        if(i->seg_idx >= i->nseg) {
            ret = opus_next_page(i);
            if(ret) {
                return ret;
            }
            continue;
        }

        l = i->lace[i->seg_idx++];

        if(discard) {
            if(f_lseek(&i->fil, f_tell(&i->fil) + l) != FR_OK) {
                return -2;
            }
        } else {
            if(i->pkt->length + l > OPUS_MAX_PACKET_SIZE) {
                return -3;
            }
            if(f_read(&i->fil, i->pkt->data + i->pkt->length, l, &br) != FR_OK || br != l) {
                return -2;
            }
            i->pkt->length += l;
        }

        if(l < 255) {
            return 0;
        }
    }
}

static int opus_parse_head(opus_info_t *i) {
    const uint8_t *d = i->pkt->data;

    if(i->pkt->length < 19 || memcmp(d, "OpusHead", 8) != 0) {
        return -4;
    }
    if((d[8] >> 4) != 0) {
        return -4;
    }

    i->file_channels = d[9];
    if(d[18] != 0 || i->file_channels < 1 || i->file_channels > OPUS_CHANNELS) {
        return -5;
    }

    i->pre_skip = (uint32_t)d[10] | ((uint32_t)d[11] << 8);
    i->input_rate = (uint32_t)d[12] | ((uint32_t)d[13] << 8) | ((uint32_t)d[14] << 16) |
                    ((uint32_t)d[15] << 24);
    i->to_skip = (uint32_t)(((uint64_t)i->pre_skip * OPUS_RATE) / 48000u);
    return 0;
}

static int opus_open(opus_info_t *i, const char *path) {
    memset(i, 0, sizeof(*i));
    i->limit = -1;
    i->pkt = &opus_packets[0];

    if(f_open(&i->fil, path, FA_READ) != FR_OK) {
        return -1;
    }

    if(opus_decoder_ctl(opus_decoder, OPUS_RESET_STATE) != OPUS_OK) {
        f_close(&i->fil);
        return -6;
    }

    i->active = 1;
    return 0;
}

static int opus_process(opus_info_t *i) {
    int ret = 0;

    while(i->active && (fifo_size(&i2s_tx_fifo) < (2 * I2S_TX_SAMPLES_HALF))) {
        ret = opus_next_packet(i, i->stage == 1);
        if(ret) {
            if(ret > 0 && i->stage < 2) {
                ret = -2;
            }
            break;
        }

        if(i->stage == 0) {
            ret = opus_parse_head(i);
            if(ret) {
                break;
            }
            i->stage = 1;
            continue;
        }
        if(i->stage == 1) {
            i->stage = 2;
            continue;
        }
        if(i->pkt->length == 0) {
            continue;
        }

        const int n = opus_decode(opus_decoder, i->pkt->data, i->pkt->length, opus_buffer,
                                  OPUS_MAX_FRAME_SAMPLES, 0);
        if(n <= 0) {
            continue;
        }

        int off = 0;
        if(i->to_skip) {
            off = (n < (int)i->to_skip) ? n : (int)i->to_skip;
            i->to_skip -= (uint32_t)off;
        }
        int cnt = n - off;

        if(i->limit >= 0 && i->emitted + cnt > i->limit) {
            cnt = (i->limit > i->emitted) ? (int)(i->limit - i->emitted) : 0;
        }

        if(cnt <= 0) {
            if(i->limit >= 0 && i->emitted >= i->limit) {
                ret = 1;
                break;
            }
            continue;
        }

        i->emitted += cnt;

        for(int k = 0; k < cnt; k++) {
            const int16_t l = (opus_buffer + (off * OPUS_CHANNELS))[(2 * k) + 0];
            const int16_t r = (opus_buffer + (off * OPUS_CHANNELS))[(2 * k) + 1];
            const int16_t mono = (l + r) / 2;
            fifo_write(&i2s_tx_fifo, &mono, sizeof(mono));
        }
    }

    if(ret) {
        i->active = 0;
        f_close(&i->fil);
        return (ret > 0) ? 0 : ret;
    }

    return i->active;
}

int main() {
    HAL_Init();
    SystemClock_Config();
    PeriphCommonClock_Config();
    MX_DMA_Init();
    MX_GPIO_Init();
    MX_I2C1_Init();
    MX_I2S2_Init();
    MX_I2S3_Init();
    MX_SPI1_Init();
    MX_TIM9_Init();
    MX_USART2_UART_Init();

    fifo_init(&i2s_tx_fifo);
    fifo_init(&i2s_rx_fifo);
    pdm2pcm_init(&pdm2pcm);

    // mad_stream_init(&mp3_stream);
    // mad_frame_init(&mp3_frame);
    // mad_synth_init(&mp3_synth);

    // const int opus_decoder_size = opus_decoder_get_size(OPUS_CHANNELS);
    // const int opus_decoder_status = opus_decoder_init(opus_decoder, OPUS_RATE, OPUS_CHANNELS);
    // if((opus_decoder_size <= 0) || (opus_decoder_size > (int)sizeof(opus_decoder_memory)) ||
    //    (opus_decoder_status != OPUS_OK)) {
    //     while(1) {
    //         HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    //     }
    // }

    const int opus_encoder_size = opus_encoder_get_size(OPUS_CHANNELS);
    const int opus_encoder_status = opus_encoder_init(opus_encoder, OPUS_RATE, OPUS_CHANNELS,
                                                      OPUS_APPLICATION_RESTRICTED_LOWDELAY);
    if((opus_encoder_size <= 0) || (opus_encoder_size > (int)sizeof(opus_encoder_memory)) ||
       (opus_encoder_status != OPUS_OK)) {
        while(1) {
            HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
        }
    }

    uart_init(&uart2, &huart2);

    lwip_init();

    struct netif netif1 = {0};

    ppp_pcb *ppp = pppos_create(&netif1, uart_output, uart_link, &uart2);
    ppp_connect(ppp, 0);

    cs43l22_init();

    struct rtp_pcb rtp;
    rtp_init(&rtp, rtp_recv, NULL);
    rtp_bind(&rtp, IP_ADDR_ANY, 5004);

    rtp_init(&rtp_tx, NULL, NULL);
    ip4_addr_t destination;
    IP4_ADDR(&destination, 192, 168, 7, 1);
    rtp_connect(&rtp_tx, &destination, 5004);

    FRESULT result;

    // const MKFS_PARM param = {
    //     .fmt = FM_FAT32,
    //     .n_fat = 1,
    //     .align = 0,
    //     .n_root = 0,
    //     .au_size = 0,
    // };
    // result = f_mkfs("", &param, fs_work, sizeof(fs_work));
    // while(result != FR_OK) {
    //     HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    // }

    FATFS fs;
    result = f_mount(&fs, "", 0);
    while(result != FR_OK) {
        HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    }

    static ftp_fs_t ftp_fs;
    static ftp_fs_ops_t ftp_filesystem;
    ftp_fs_init(&ftp_fs, &ftp_filesystem, "SD");
    ftp_server_t *ftp_server = NULL;
    ftp_server_start(&ftp_server, &ftp_filesystem);

    // result = wav_open("bad_apple.wav");
    // while((result != FR_OK) || (wav_info.bits > 16)) {
    //     HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    // }
    // i2s_tx_start(I2S_AUDIOFREQ_44K);

    // FIL mp3_file;
    // result = mp3_open(&mp3_file, "dywizjon_303.mp3", &mp3_info);
    // while(result != FR_OK) {
    //     HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    // }
    // i2s_tx_start(I2S_AUDIOFREQ_48K);

    // const int r = opus_open(&opus_info, "file.opus");
    // while(r != 0) {
    //     HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    // }
    // i2s_tx_start(I2S_AUDIOFREQ_48K);

    // i2s_tx_start(I2S_AUDIOFREQ_8K);

    i2s_tx_start(I2S_AUDIOFREQ_48K);
    i2s_rx_start(I2S_AUDIOFREQ_48K);

    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_12, GPIO_PIN_SET);

    while(1) {
        i2s_rx_process();
        i2s_tx_process();

        // wav_process();
        // mp3_process(&mp3_info);
        // opus_process(&opus_info);
        // opus_process_packet();
        opus_process_sending();

        uart_loop(&uart2, ppp);
        sys_check_timeouts();
    }

    return 0;
}
