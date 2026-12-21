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

#include <ff.h>

#include "audio.h"
#include "fifo.h"
#include "ftp_fs.h"
#include "timer.h"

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
void MX_CRC_Init();
void MX_PDM2PCM_Init();

// static uint8_t fs_work[FF_MAX_SS] __attribute__((aligned(4)));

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
    MX_CRC_Init();
    MX_PDM2PCM_Init();

    uart_init(&uart2, &huart2);

    lwip_init();

    struct netif netif1 = {0};

    ppp_pcb *ppp = pppos_create(&netif1, uart_output, uart_link, &uart2);
    ppp_connect(ppp, 0);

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

    audio_dev_init();

    // audio_proc_t *sink = NULL;
    audio_proc_t *sink = audio_proc_create_sink_file_wav("recording.wav");
    // audio_proc_t *sink = audio_proc_create_sink_stream(192, 168, 7, 1, 5004);

    audio_proc_t *src = NULL;
    // audio_proc_t *src = audio_proc_create_src_file_wav("bad_apple.wav");
    // audio_proc_t *src = audio_proc_create_src_file_mp3("dywizjon_303.mp3");
    // audio_proc_t *src = audio_proc_create_src_file_opus("file.opus");
    // audio_proc_t *src = audio_proc_create_src_stream();

    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_12, GPIO_PIN_SET);

    uint32_t start = HAL_GetTick();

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

        if((HAL_GetTick() - start) > 10000) {
            if(sink != NULL) {
                audio_proc_destroy(sink);
                sink = NULL;
            }
            HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
        }

        uart_loop(&uart2, ppp);
        sys_check_timeouts();
    }

    return 0;
}
