#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <stm32f4xx_hal.h>

#include "audio.h"

#define DMA_BUFFER_HALF_OUT 1024
#define DMA_BUFFER_HALF_IN  1024

#define PDM2PCM_CIC_ORDER 3
#define PDM2PCM_FIR_TAPS  (sizeof(fir_coefficients) / sizeof(fir_coefficients[0]))
#define PDM2PCM_FIR_GAIN  32767

// TODO: only for 48kHz
static const int64_t fir_coefficients[] = {
    -103,  -114,  -142,  -188,  -251,  -331,  -426,   -533,  -651,  -776,  -905,  -1035, -1160,
    -1278, -1385, -1477, -1552, -1608, -1642, +31114, -1642, -1608, -1552, -1477, -1385, -1278,
    -1160, -1035, -905,  -776,  -651,  -533,  -426,   -331,  -251,  -188,  -142,  -114,  -103,
};

typedef struct {
    int64_t integrators[PDM2PCM_CIC_ORDER];
    int64_t combs[PDM2PCM_CIC_ORDER];
    uint32_t decimation_value;
    uint32_t decimation_counter;
    int64_t gain;
    int64_t fir[PDM2PCM_FIR_TAPS];
    uint32_t fir_index;
} pdm2pcm_t;

extern I2C_HandleTypeDef hi2c1;
extern I2S_HandleTypeDef hi2s2;
extern I2S_HandleTypeDef hi2s3;

static int16_t out_dma_buffer[2 * DMA_BUFFER_HALF_OUT];
static fifo_t out_fifo;
static volatile uint8_t out_flag = 0;

static uint16_t in_dma_buffer[2 * DMA_BUFFER_HALF_IN];
static fifo_t in_fifo;
static volatile uint8_t in_flag = 0;
static pdm2pcm_t pdm2pcm;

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

static void pdm2pcm_init(pdm2pcm_t *state, const uint32_t decimation_additional) {
    state->decimation_value = 32 * decimation_additional;
    state->decimation_counter = 0;
    state->gain = 1;
    for(uint32_t i = 0; i < PDM2PCM_CIC_ORDER; i++) {
        state->integrators[i] = 0;
        state->combs[i] = 0;
        state->gain *= state->decimation_value;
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

            state->decimation_counter++;

            if(state->decimation_counter >= state->decimation_value) {
                state->decimation_counter = 0;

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

                state->fir[state->fir_index] = pcm_value;

                int64_t accumulator = 0;
                for(uint32_t i = 0; i < PDM2PCM_FIR_TAPS; i++) {
                    const uint32_t index =
                        (state->fir_index + PDM2PCM_FIR_TAPS - i) % PDM2PCM_FIR_TAPS;
                    accumulator += (state->fir[index] * fir_coefficients[i]);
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
                fifo_write(&in_fifo, &pcm_sample, sizeof(pcm_sample));
            }
        }
    }
}

void audio_dev_init() {
    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_4, GPIO_PIN_SET);

    cs43l22_write(0x04, 0xaf);
    cs43l22_write(0x06, 0x07);
    cs43l22_write(0x02, 0x9e);

    fifo_init(&out_fifo);
    fifo_init(&in_fifo);
    pdm2pcm_init(&pdm2pcm, 1);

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
        pdm2pcm_process(&pdm2pcm, &in_dma_buffer[0], DMA_BUFFER_HALF_IN);
    }

    if(in_flag & 0x02) {
        in_flag &= ~0x02;
        pdm2pcm_process(&pdm2pcm, &in_dma_buffer[DMA_BUFFER_HALF_IN], DMA_BUFFER_HALF_IN);
    }
}

void audio_dev_set_rate(const audio_dev_t dev, const audio_rate_t rate) {
    if(dev == AUDIO_DEV_IN) {
        uint32_t plli2s_n;
        uint32_t i2s_rate;

        switch(rate) {
            case AUDIO_RATE_8: {
                plli2s_n = 197;
                i2s_rate = I2S_AUDIOFREQ_48K;
                pdm2pcm_init(&pdm2pcm, 6);
            } break;
            case AUDIO_RATE_44_1: {
                plli2s_n = 203;
                i2s_rate = I2S_AUDIOFREQ_44K;
                pdm2pcm_init(&pdm2pcm, 1); // TODO: not quite
            } break;
            case AUDIO_RATE_48: {
                plli2s_n = 197;
                i2s_rate = I2S_AUDIOFREQ_48K;
                pdm2pcm_init(&pdm2pcm, 1);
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
