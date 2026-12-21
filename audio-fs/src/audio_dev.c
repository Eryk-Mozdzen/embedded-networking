#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <pdm2pcm_glo.h>
#include <stm32f4xx_hal.h>

#include "audio.h"

#define DMA_BUFFER_HALF_OUT 1024
#define DMA_BUFFER_HALF_IN  1024
#define PDM2PCM_SAMPLES     128

extern I2C_HandleTypeDef hi2c1;
extern I2S_HandleTypeDef hi2s2;
extern I2S_HandleTypeDef hi2s3;
extern PDM_Filter_Handler_t PDM1_filter_handler;

static int16_t out_dma_buffer[2 * DMA_BUFFER_HALF_OUT];
static fifo_t out_fifo;
static volatile uint8_t out_flag = 0;

static uint16_t in_dma_buffer[2 * DMA_BUFFER_HALF_IN];
static uint16_t pdm2pcm_buffer[DMA_BUFFER_HALF_IN];
static fifo_t in_fifo;
static volatile uint8_t in_flag = 0;

void HAL_I2S_TxHalfCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s3) {
        out_flag |= 0x01;
    }
}

void HAL_I2S_TxCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s3) {
        out_flag |= 0x02;
    }
}

void HAL_I2S_RxHalfCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s2) {
        in_flag |= 0x01;
    }
}

void HAL_I2S_RxCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s2) {
        in_flag |= 0x02;
    }
}

static void cs43l22_write(const uint8_t reg, const uint8_t value) {
    HAL_I2C_Mem_Write(&hi2c1, 0x94, reg, 1, (uint8_t *)&value, sizeof(value), HAL_MAX_DELAY);
}

void audio_dev_init() {
    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_4, GPIO_PIN_SET);

    cs43l22_write(0x04, 0xaf);
    cs43l22_write(0x06, 0x07);
    cs43l22_write(0x02, 0x9e);

    fifo_init(&out_fifo);
    fifo_init(&in_fifo);

    audio_dev_set_rate(AUDIO_DEV_IN, AUDIO_RATE_48);
    audio_dev_set_rate(AUDIO_DEV_OUT, AUDIO_RATE_48);
}

void audio_dev_process() {
    if(out_flag & 0x01) {
        out_flag &= ~0x01;
        for(uint32_t i = 0; i < DMA_BUFFER_HALF_OUT; i += 2) {
            int16_t sample;
            if(fifo_read(&out_fifo, (uint8_t *)&sample, sizeof(sample))) {
                out_dma_buffer[i + 0] = sample;
                out_dma_buffer[i + 1] = sample;
            } else {
                out_dma_buffer[i + 0] = 0;
                out_dma_buffer[i + 1] = 0;
            }
        }
    }

    if(out_flag & 0x02) {
        out_flag &= ~0x02;
        for(uint32_t i = 0; i < DMA_BUFFER_HALF_OUT; i += 2) {
            int16_t sample;
            if(fifo_read(&out_fifo, (uint8_t *)&sample, sizeof(sample))) {
                out_dma_buffer[DMA_BUFFER_HALF_OUT + i + 0] = sample;
                out_dma_buffer[DMA_BUFFER_HALF_OUT + i + 1] = sample;
            } else {
                out_dma_buffer[DMA_BUFFER_HALF_OUT + i + 0] = 0;
                out_dma_buffer[DMA_BUFFER_HALF_OUT + i + 1] = 0;
            }
        }
    }

    if(in_flag & 0x01) {
        in_flag &= ~0x01;
        int16_t pcm[PDM2PCM_SAMPLES];
        for(uint32_t i = 0; i < DMA_BUFFER_HALF_IN; ++i) {
            const uint16_t pdm = in_dma_buffer[i];
            pdm2pcm_buffer[i] = (uint16_t)((pdm << 8) | (pdm >> 8));
        }
        PDM_Filter(pdm2pcm_buffer, pcm, &PDM1_filter_handler);
        fifo_write(&in_fifo, pcm, sizeof(pcm));
    }

    if(in_flag & 0x02) {
        in_flag &= ~0x02;
        int16_t pcm[PDM2PCM_SAMPLES];
        for(uint32_t i = 0; i < DMA_BUFFER_HALF_IN; ++i) {
            const uint16_t pdm = in_dma_buffer[DMA_BUFFER_HALF_IN + i];
            pdm2pcm_buffer[i] = (uint16_t)((pdm << 8) | (pdm >> 8));
        }
        PDM_Filter(pdm2pcm_buffer, pcm, &PDM1_filter_handler);
        fifo_write(&in_fifo, pcm, sizeof(pcm));
    }
}

void audio_dev_set_rate(const audio_dev_t dev, const audio_rate_t rate) {
    if(dev == AUDIO_DEV_IN) {
        uint32_t plli2s_n;
        uint32_t i2s_rate;

        // switch(rate) {
        //     case AUDIO_RATE_8: {
        plli2s_n = 197;
        i2s_rate = I2S_AUDIOFREQ_32K;
        //    } break;
        //    case AUDIO_RATE_44_1: {
        //        plli2s_n = 203;
        //        i2s_rate = I2S_AUDIOFREQ_44K;
        //    } break;
        //    case AUDIO_RATE_48: {
        //        plli2s_n = 197;
        //        i2s_rate = I2S_AUDIOFREQ_48K;
        //    } break;
        //    default: {
        //        return;
        //    } break;
        //}

        HAL_I2S_DMAStop(&hi2s2);
        HAL_I2S_DMAStop(&hi2s3);

        RCC_PeriphCLKInitTypeDef clk = {0};
        clk.PeriphClockSelection = RCC_PERIPHCLK_I2S;
        clk.PLLI2S.PLLI2SM = 4;
        clk.PLLI2S.PLLI2SN = plli2s_n;
        clk.PLLI2S.PLLI2SR = 4;
        HAL_RCCEx_PeriphCLKConfig(&clk);

        hi2s2.Init.AudioFreq = i2s_rate;

        HAL_I2S_Init(&hi2s2);
        HAL_I2S_Init(&hi2s3);

        in_flag = 0;
        out_flag = 0;

        HAL_I2S_Receive_DMA(&hi2s2, (uint16_t *)in_dma_buffer, 2 * DMA_BUFFER_HALF_IN);
        HAL_I2S_Transmit_DMA(&hi2s3, (uint16_t *)out_dma_buffer, 2 * DMA_BUFFER_HALF_OUT);
    }

    if(dev == AUDIO_DEV_OUT) {
        uint32_t plli2s_n;
        uint32_t i2s_rate;

        switch(rate) {
            case AUDIO_RATE_8: {
                plli2s_n = 205;
                i2s_rate = I2S_AUDIOFREQ_8K;
            } break;
            case AUDIO_RATE_44_1: {
                plli2s_n = 203;
                i2s_rate = I2S_AUDIOFREQ_44K;
            } break;
            case AUDIO_RATE_48: {
                plli2s_n = 197;
                i2s_rate = I2S_AUDIOFREQ_48K;
            } break;
            default: {
                return;
            } break;
        }

        HAL_I2S_DMAStop(&hi2s2);
        HAL_I2S_DMAStop(&hi2s3);

        RCC_PeriphCLKInitTypeDef clk = {0};
        clk.PeriphClockSelection = RCC_PERIPHCLK_I2S;
        clk.PLLI2S.PLLI2SM = 4;
        clk.PLLI2S.PLLI2SN = plli2s_n;
        clk.PLLI2S.PLLI2SR = 4;
        HAL_RCCEx_PeriphCLKConfig(&clk);

        hi2s3.Init.AudioFreq = i2s_rate;

        HAL_I2S_Init(&hi2s2);
        HAL_I2S_Init(&hi2s3);

        in_flag = 0;
        out_flag = 0;

        HAL_I2S_Receive_DMA(&hi2s2, (uint16_t *)in_dma_buffer, 2 * DMA_BUFFER_HALF_IN);
        HAL_I2S_Transmit_DMA(&hi2s3, (uint16_t *)out_dma_buffer, 2 * DMA_BUFFER_HALF_OUT);
    }
}

fifo_t *audio_dev_get_fifo(const audio_dev_t dev) {
    switch(dev) {
        case AUDIO_DEV_IN: {
            return &in_fifo;
        } break;
        case AUDIO_DEV_OUT: {
            return &out_fifo;
        } break;
    }
    return NULL;
}

bool audio_dev_is_half_full(const audio_dev_t dev) {
    switch(dev) {
        case AUDIO_DEV_IN: {
            return (fifo_size(&in_fifo) > (2 * DMA_BUFFER_HALF_IN));
        } break;
        case AUDIO_DEV_OUT: {
            return (fifo_size(&out_fifo) > (2 * DMA_BUFFER_HALF_OUT));
        } break;
    }
    return true;
}
