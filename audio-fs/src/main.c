#include <stm32f4xx_hal.h>

#include <lwip/ftp.h>
#include <lwip/init.h>
#include <lwip/timeouts.h>

#include <ff.h>

#include "audio.h"
#include "ftp_port.h"
#include "pppos.h"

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

    lwip_init();

    struct netif netif1;
    pppos_start(&netif1);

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

    static ftp_port_t ftp_port;
    static ftp_fs_ops_t ftp_port_filesystem;
    ftp_port_init(&ftp_port, &ftp_port_filesystem, "SD");
    ftp_server_t *ftp_server = NULL;
    ftp_server_start(&ftp_server, &ftp_port_filesystem);

    audio_dev_init();

    // audio_proc_t *sink = NULL;
    audio_proc_t *sink = audio_proc_create_sink_file_wav("recording.wav");
    // audio_proc_t *sink = audio_proc_create_sink_file_opus("recording.opus");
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

        sys_check_timeouts();
    }

    return 0;
}
