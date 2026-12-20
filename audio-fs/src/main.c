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
#include <opus.h>

#include "audio.h"
#include "fifo.h"
#include "ftp_fs.h"
#include "timer.h"

#define OPUS_PAYLOAD_TYPE      96
#define OPUS_PACKET_QUEUE_SIZE 3
#define OPUS_MAX_PACKET_SIZE   512
#define OPUS_RATE              8000
#define OPUS_CHANNELS 1
#define OPUS_MAX_FRAME_SAMPLES    960
#define OPUS_DECODER_MEMORY_SIZE  27064
#define OPUS_ENCODER_MEMORY_SIZE  (24 * 1024)
#define OPUS_ENCODER_PACKET_BYTES 512
#define OPUS_ENCODER_PCM_SAMPLES  160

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
}*/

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

    // const int opus_decoder_size = opus_decoder_get_size(OPUS_CHANNELS);
    // const int opus_decoder_status = opus_decoder_init(opus_decoder, OPUS_RATE, OPUS_CHANNELS);
    // if((opus_decoder_size <= 0) || (opus_decoder_size > (int)sizeof(opus_decoder_memory)) ||
    //    (opus_decoder_status != OPUS_OK)) {
    //     while(1) {
    //         HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    //     }
    // }

    // const int opus_encoder_size = opus_encoder_get_size(OPUS_CHANNELS);
    // const int opus_encoder_status = opus_encoder_init(opus_encoder, OPUS_RATE, OPUS_CHANNELS,
    //                                                   OPUS_APPLICATION_RESTRICTED_LOWDELAY);
    // if((opus_encoder_size <= 0) || (opus_encoder_size > (int)sizeof(opus_encoder_memory)) ||
    //    (opus_encoder_status != OPUS_OK)) {
    //     while(1) {
    //         HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    //     }
    // }

    uart_init(&uart2, &huart2);

    lwip_init();

    struct netif netif1 = {0};

    ppp_pcb *ppp = pppos_create(&netif1, uart_output, uart_link, &uart2);
    ppp_connect(ppp, 0);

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

    // const int r = opus_open(&opus_info, "file.opus");
    // while(r != 0) {
    //     HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    // }
    // i2s_tx_start(I2S_AUDIOFREQ_48K);

    // i2s_tx_start(I2S_AUDIOFREQ_8K);

    // i2s_tx_start(I2S_AUDIOFREQ_48K);
    // i2s_rx_start(I2S_AUDIOFREQ_48K);

    audio_dev_init();

    audio_proc_t *sink = NULL;
    // audio_proc_t *src = audio_proc_create_src_file_wav("bad_apple.wav");
    // audio_proc_t *src = audio_proc_create_src_file_mp3("dywizjon_303.mp3");
    audio_proc_t *src = audio_proc_create_src_file_opus("file.opus");

    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_12, GPIO_PIN_SET);

    while(1) {
        audio_dev_process();

        if(sink != NULL) {
            audio_proc_process(sink);
        }

        if(src != NULL) {
            if(audio_proc_process(src)) {
                audio_proc_destroy(src);
                src = NULL;
            }
        }

        uart_loop(&uart2, ppp);
        sys_check_timeouts();
    }

    return 0;
}
