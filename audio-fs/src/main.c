#include <string.h>

#include <stm32f4xx_hal.h>

#include <dhserver.h>
#include <tusb.h>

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

#define AUDIO_I2C_ADDR            0x94
#define AUDIO_BUFFER_SIZE         3000
#define HALF_SAMPLES              1024
#define RTP_OPUS_PAYLOAD_TYPE     96
#define RTP_PACKET_QUEUE_SIZE     3
#define RTP_MAX_OPUS_PACKET_SIZE  512
#define OPUS_RATE                 48000
#define OPUS_MAX_FRAME_SAMPLES    960
/* Hold multiple 20 ms, 48 kHz Opus frames while I2S DMA drains samples. */
#define PCM_RING_FRAMES           1536
#define OPUS_DECODER_STORAGE_SIZE 27064

uint8_t tud_network_mac_address[6];
uint32_t uid[3];

extern I2C_HandleTypeDef hi2c1;
extern I2S_HandleTypeDef hi2s3;
extern UART_HandleTypeDef huart2;

void SystemClock_Config();
void MX_DMA_Init();
void MX_GPIO_Init();
void MX_USB_OTG_FS_PCD_Init();
void MX_I2C1_Init();
void MX_I2S3_Init();
void MX_SPI1_Init();
void MX_TIM9_Init();
void MX_USART2_UART_Init();

static struct netif *netif_usb;
typedef struct {
    uint16_t length;
    uint8_t data[RTP_MAX_OPUS_PACKET_SIZE];
} opus_packet_t;

static opus_packet_t opus_packets[RTP_PACKET_QUEUE_SIZE];
static volatile uint8_t opus_packet_head;
static volatile uint8_t opus_packet_tail;
static int16_t opus_pcm[PCM_RING_FRAMES * 2];
static volatile uint16_t opus_pcm_head;
static volatile uint16_t opus_pcm_tail;
static uint64_t opus_decoder_storage[OPUS_DECODER_STORAGE_SIZE / sizeof(uint64_t)];
static OpusDecoder *opus_decoder_state = (OpusDecoder *)opus_decoder_storage;
uint8_t opus_decoder_stack[8192] __attribute__((aligned(8), used));
// static uint8_t fs_work[FF_MAX_SS] __attribute__((aligned(4)));

typedef struct {
    UART_HandleTypeDef *huart;
    fifo_t fifo_tx;
    fifo_t fifo_rx;
    timer_t timeout_tx;
    timer_t timeout_rx;
    uint8_t dma_tx_buffer[8192];
    uint8_t dma_rx_buffer[8192];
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

static err_t netif_linkoutput(struct netif *netif, struct pbuf *p) {
    (void)netif;

    while(1) {
        if(!tud_ready()) {
            return ERR_USE;
        }

        if(tud_network_can_xmit(p->tot_len)) {
            tud_network_xmit(p, 0);
            return ERR_OK;
        }

        tud_task();
    }
}

static err_t netif_output(struct netif *netif, struct pbuf *p, const ip4_addr_t *addr) {
    return etharp_output(netif, p, addr);
}

static err_t netif_initialize(struct netif *netif) {
    netif->hwaddr_len = sizeof(tud_network_mac_address);
    memcpy(netif->hwaddr, tud_network_mac_address, netif->hwaddr_len);

    netif->mtu = CFG_TUD_NET_MTU;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_LINK_UP | NETIF_FLAG_UP;
    netif->state = NULL;
    netif->name[0] = 'E';
    netif->name[1] = 'X';
    netif->linkoutput = netif_linkoutput;
    netif->output = netif_output;

    return ERR_OK;
}

static void netif_link(struct netif *netif) {
    const bool link_up = netif_is_link_up(netif);
    tud_network_link_state(0, link_up);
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

    if(packet->payload_type != RTP_OPUS_PAYLOAD_TYPE || packet->payload_length == 0 ||
       packet->payload_length > RTP_MAX_OPUS_PACKET_SIZE) {
        return;
    }

    uint8_t head = opus_packet_head;
    uint8_t next = (uint8_t)((head + 1U) % RTP_PACKET_QUEUE_SIZE);
    if(next == opus_packet_tail) {
        /* Drop the new packet when the decoder falls behind. */
        return;
    }

    opus_packets[head].length = packet->payload_length;
    memcpy(opus_packets[head].data, packet->payload, packet->payload_length);
    opus_packet_head = next;
}

__attribute__((noinline, used)) int
opus_decode_packet(OpusDecoder *decoder, opus_packet_t *packet, int16_t *pcm) {
    return opus_decode(decoder, packet->data, packet->length, pcm, OPUS_MAX_FRAME_SAMPLES, 0);
}

__attribute__((naked, noinline)) static int
opus_decode_packet_on_decoder_stack(OpusDecoder *, opus_packet_t *, int16_t *) {
    __asm volatile("push {r4, r5, lr}\n"
                   "mov r4, sp\n"
                   "mov r5, r2\n"
                   "ldr r2, =opus_decoder_stack\n"
                   "ldr r3, =8192\n"
                   "add r2, r2, r3\n"
                   "mov sp, r2\n"
                   "mov r2, r5\n"
                   "bl opus_decode_packet\n"
                   "mov sp, r4\n"
                   "pop {r4, r5, pc}\n");
}

static void opus_process_packet(void) {
    uint8_t tail = opus_packet_tail;
    if(tail == opus_packet_head) {
        return;
    }

    opus_packet_t *packet = &opus_packets[tail];
    uint16_t head = opus_pcm_head;
    uint16_t tail_pcm = opus_pcm_tail;
    uint16_t used = (uint16_t)((head + PCM_RING_FRAMES - tail_pcm) % PCM_RING_FRAMES);
    uint16_t free_frames = (uint16_t)(PCM_RING_FRAMES - 1U - used);
    if(free_frames < OPUS_MAX_FRAME_SAMPLES) {
        return;
    }

    if(tail_pcm != 0U) {
        uint16_t first_frames = (uint16_t)(PCM_RING_FRAMES - tail_pcm);
        if(first_frames > used) {
            first_frames = used;
        }
        uint16_t second_frames = (uint16_t)(used - first_frames);
        if(second_frames != 0U) {
            memmove(&opus_pcm[first_frames * 2U], opus_pcm,
                    second_frames * 2U * sizeof(opus_pcm[0]));
        }
        if(first_frames != 0U) {
            memmove(opus_pcm, &opus_pcm[tail_pcm * 2U], first_frames * 2U * sizeof(opus_pcm[0]));
        }
        opus_pcm_tail = 0;
    }
    opus_pcm_head = used;

    int frames =
        opus_decode_packet_on_decoder_stack(opus_decoder_state, packet, &opus_pcm[used * 2U]);
    opus_packet_tail = (uint8_t)((tail + 1U) % RTP_PACKET_QUEUE_SIZE);
    if(frames > 0 && frames <= OPUS_MAX_FRAME_SAMPLES) {
        opus_pcm_head = (uint16_t)(used + (uint16_t)frames);
    }
}

static void opus_fill_half(int16_t *dst) {
    for(uint32_t i = 0; i < HALF_SAMPLES / 2U; ++i) {
        uint16_t tail = opus_pcm_tail;
        if(tail == opus_pcm_head) {
            dst[i * 2U] = 0;
            dst[i * 2U + 1U] = 0;
        } else {
            dst[i * 2U] = opus_pcm[tail * 2U];
            dst[i * 2U + 1U] = opus_pcm[tail * 2U + 1U];
            opus_pcm_tail = (uint16_t)((tail + 1U) % PCM_RING_FRAMES);
        }
    }
}

bool tud_network_recv_cb(const uint8_t *src, uint16_t size) {
    struct netif *netif = netif_usb;

    if(size) {
        struct pbuf *p = pbuf_alloc(PBUF_RAW, size, PBUF_POOL);

        if(p == NULL) {
            return false;
        }

        pbuf_take(p, src, size);

        if(netif->input(p, netif) != ERR_OK) {
            pbuf_free(p);
        }

        tud_network_recv_renew();
    }

    return true;
}

uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg) {
    (void)arg;

    struct pbuf *p = ref;

    return pbuf_copy_partial(p, dst, p->tot_len, 0);
}

void OTG_FS_IRQHandler() {
    tud_int_handler(0);
}

static void cs43l22_write(uint8_t reg, uint8_t value) {
    HAL_I2C_Mem_Write(&hi2c1, AUDIO_I2C_ADDR, reg, 1, &value, sizeof(value), HAL_MAX_DELAY);
}

static void cs43l22_init() {
    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_4, GPIO_PIN_SET);

    cs43l22_write(0x04, 0xaf);
    cs43l22_write(0x06, 0x07);
    cs43l22_write(0x02, 0x9e);
}

/*typedef struct {
    uint16_t channels;
    uint32_t sample_rate;
    uint16_t bits;
    uint32_t data_size;
} wav_info_t;

static int rd32(FIL *f, uint32_t *v) {
    UINT br;
    return f_read(f, v, 4, &br) == FR_OK && br == 4;
}

FRESULT wav_open(FIL *f, const char *path, wav_info_t *w) {
    UINT br;
    uint8_t hdr[12];
    FRESULT res = f_open(f, path, FA_OPEN_EXISTING | FA_READ);
    if(res != FR_OK) {
        return res;
    }

    if((f_read(f, hdr, 12, &br) != FR_OK) || (br != 12) || memcmp(hdr, "RIFF", 4) ||
       memcmp(hdr + 8, "WAVE", 4)) {
        return FR_INVALID_OBJECT;
    }

    int have_fmt = 0;
    while(1) {
        uint8_t id[4];
        uint32_t size;
        if((f_read(f, id, 4, &br) != FR_OK) || (br != 4)) {
            return FR_INVALID_OBJECT;
        }
        if(!rd32(f, &size)) {
            return FR_INVALID_OBJECT;
        }

        if(!memcmp(id, "fmt ", 4)) {
            uint8_t fmt[16];
            if((size < 16) || (f_read(f, fmt, 16, &br) != FR_OK) || (br != 16)) {
                return FR_INVALID_OBJECT;
            }
            uint16_t tag = fmt[0] | (fmt[1] << 8);
            w->channels = fmt[2] | (fmt[3] << 8);
            w->sample_rate = fmt[4] | (fmt[5] << 8) | (fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            w->bits = fmt[14] | (fmt[15] << 8);
            if(tag != 1) {
                return FR_INVALID_OBJECT;
            }
            have_fmt = 1;
            f_lseek(f, f_tell(f) + (size - 16) + (size & 1));
        } else if(!memcmp(id, "data", 4)) {
            if(!have_fmt) {
                return FR_INVALID_OBJECT;
            }
            w->data_size = size;
            return FR_OK;
        } else {
            f_lseek(f, f_tell(f) + size + (size & 1));
        }
    }
}*/

/*#define MP3_INPUT_SIZE 4096

typedef struct {
    FIL *file;
    struct mad_stream stream;
    struct mad_frame frame;
    struct mad_synth synth;
    uint8_t input[MP3_INPUT_SIZE + MAD_BUFFER_GUARD];
    uint16_t pcm_frames;
    uint16_t pcm_pos;
    uint8_t eof;
    uint8_t guard_added;
    uint8_t finished;
} mp3_info_t;

FRESULT mp3_open(FIL *f, const char *path, mp3_info_t *m) {
    FRESULT res = f_open(f, path, FA_OPEN_EXISTING | FA_READ);
    if(res != FR_OK) {
        return res;
    }

    memset(m, 0, sizeof(*m));
    m->file = f;
    mad_stream_init(&m->stream);
    mad_frame_init(&m->frame);
    mad_synth_init(&m->synth);
    return FR_OK;
}

static int mp3_refill(mp3_info_t *m) {
    const uint8_t *next = m->stream.next_frame;
    unsigned int leftover = 0;
    UINT br = 0;

    if(m->stream.buffer && next && next <= m->stream.bufend) {
        leftover = (unsigned int)(m->stream.bufend - next);
        memmove(m->input, next, leftover);
    }

    if(!m->eof && leftover < MP3_INPUT_SIZE) {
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

    mad_stream_buffer(&m->stream, m->input, length);
    return 1;
}

static int16_t mp3_to_s16(mad_fixed_t sample) {
    // libmad PCM has 28 fractional bits; retain the top 16 signed bits.
    sample += (1L << (MAD_F_FRACBITS - 16));
    sample >>= (MAD_F_FRACBITS + 1 - 16);
    if(sample > 32767)
        sample = 32767;
    if(sample < -32768)
        sample = -32768;
    return (int16_t)sample;
}

static int mp3_decode_frame(mp3_info_t *m) {
    while(!m->finished) {
        // mad_stream_init() has no input buffer yet.
        if(m->stream.buffer == NULL) {
            if(!mp3_refill(m))
                return 0;
        }

        if(mad_frame_decode(&m->frame, &m->stream) == 0) {
            mad_synth_frame(&m->synth, &m->frame);
            struct mad_pcm *pcm = &m->synth.pcm;
            m->pcm_frames = pcm->length;
            m->pcm_pos = 0;
            return m->pcm_frames != 0;
        }

        if(m->stream.error == MAD_ERROR_BUFLEN) {
            if(!mp3_refill(m))
                return 0;
        } else {
            // Allocation failures cannot recover by retrying the same frame.
            if(m->stream.error == MAD_ERROR_NOMEM) {
                m->finished = 1;
                return 0;
            }

            // Ensure recoverable errors advance, even on a malformed header.
            if(m->stream.this_frame && m->stream.next_frame <= m->stream.this_frame) {
                if(m->stream.this_frame + 1 >= m->stream.bufend) {
                    if(!mp3_refill(m))
                        return 0;
                } else {
                    m->stream.next_frame = m->stream.this_frame + 1;
                }
            }
            m->stream.error = MAD_ERROR_NONE;
        }
    }
    return 0;
}

int mp3_fill_half(mp3_info_t *m, int16_t *dst) {
    uint32_t samples = HALF_SAMPLES;
    while(samples && !m->finished) {
        if(m->pcm_pos >= m->pcm_frames) {
            if(!mp3_decode_frame(m))
                break;
        }

        struct mad_pcm *pcm = &m->synth.pcm;
        uint32_t frames = m->pcm_frames - m->pcm_pos;
        if(frames > samples / 2)
            frames = samples / 2;
        for(uint32_t i = 0; i < frames; ++i) {
            uint32_t src = m->pcm_pos + i;
            int16_t l = mp3_to_s16(pcm->samples[0][src]);
            int16_t r = (pcm->channels == 2) ? mp3_to_s16(pcm->samples[1][src]) : l;
            dst[2 * i] = l;
            dst[2 * i + 1] = r;
        }
        uint32_t count = frames * 2;
        dst += count;
        samples -= count;
        m->pcm_pos += frames;
    }
    if(samples)
        memset(dst, 0, samples * sizeof(*dst));
    return !m->finished;
}*/

/* libmad Layer III has multi-kilobyte local arrays. Give those calls their
 * own RAM stack without changing the Cortex-M startup stack reservation. */
/*#define MP3_DECODER_STACK_SIZE 8192
uint8_t mp3_decoder_stack[MP3_DECODER_STACK_SIZE] __attribute__((aligned(8), used));

__attribute__((naked, noinline)) static int mp3_fill_half_on_decoder_stack(mp3_info_t *,
                                                                           int16_t *) {
    __asm volatile("push {r4, lr}\n"
                   "mov r4, sp\n"
                   "ldr r2, =mp3_decoder_stack\n"
                   "ldr r3, =8192\n"
                   "add r2, r2, r3\n"
                   "mov sp, r2\n"
                   "bl mp3_fill_half\n"
                   "mov sp, r4\n"
                   "pop {r4, pc}\n");
}*/

static int16_t dma_buf[HALF_SAMPLES * 2] __attribute__((aligned(4)));

static volatile uint8_t need_fill = 0;
// static uint32_t remaining;
// static wav_info_t wi;
// static FIL wf;

void HAL_I2S_TxHalfCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s3) {
        need_fill |= 1;
    }
}

void HAL_I2S_TxCpltCallback(I2S_HandleTypeDef *hi2s) {
    if(hi2s == &hi2s3) {
        need_fill |= 2;
    }
}

/*static int fill_half(int16_t *dst) {
    UINT br;
    int16_t *out = dst;
    uint32_t items = HALF_SAMPLES;

    while(items) {
        if(remaining == 0) {
            memset(out, 0, items * 2);
            return 0;
        }

        if(wi.bits == 16 && wi.channels == 2) {
            UINT want = items * 2;
            if(want > remaining) {
                want = remaining;
            }
            f_read(&wf, out, want, &br);
            remaining -= br;
            out += br / 2;
            items -= br / 2;
            if(br < want) {
                remaining = 0;
            }
        } else {
            uint8_t tmp[256];
            uint32_t bytes_per_sample = wi.bits / 8;
            uint32_t frames_out = items / 2;
            uint32_t frames_in = sizeof tmp / (bytes_per_sample * wi.channels);
            if(frames_in > frames_out) {
                frames_in = frames_out;
            }
            UINT want = frames_in * bytes_per_sample * wi.channels;
            if(want > remaining) {
                want = remaining;
            }
            f_read(&wf, tmp, want, &br);
            remaining -= br;
            if(br < want) {
                remaining = 0;
            }

            uint32_t n = br / (bytes_per_sample * wi.channels);
            for(uint32_t i = 0; i < n; i++) {
                int16_t l, r;
                if(wi.bits == 8) {
                    l = ((int)tmp[i * wi.channels] - 128) << 8;
                    r = (wi.channels == 2) ? ((int)tmp[i * 2 + 1] - 128) << 8 : l;
                } else {
                    l = r = (int16_t)(tmp[i * 2] | (tmp[i * 2 + 1] << 8));
                }
                *out++ = l;
                *out++ = r;
            }
            items -= n * 2;
        }
    }
    return remaining != 0;
}*/

int main() {
    HAL_Init();
    SystemClock_Config();
    MX_DMA_Init();
    MX_GPIO_Init();
    MX_USB_OTG_FS_PCD_Init();
    MX_I2C1_Init();
    MX_I2S3_Init();
    MX_SPI1_Init();
    MX_TIM9_Init();
    MX_USART2_UART_Init();

    int opus_decoder_size = opus_decoder_get_size(2);
    if(opus_decoder_size <= 0 || opus_decoder_size > (int)sizeof(opus_decoder_storage) ||
       opus_decoder_init(opus_decoder_state, OPUS_RATE, 2) != OPUS_OK) {
        while(1) {
            HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
        }
    }

    uid[0] = HAL_GetUIDw0();
    uid[1] = HAL_GetUIDw1();
    uid[2] = HAL_GetUIDw2();

    tud_network_mac_address[0] = ((uint8_t *)uid)[0];
    tud_network_mac_address[1] = ((uint8_t *)uid)[1];
    tud_network_mac_address[2] = ((uint8_t *)uid)[2];
    tud_network_mac_address[3] = ((uint8_t *)uid)[3];
    tud_network_mac_address[4] = ((uint8_t *)uid)[4];
    tud_network_mac_address[5] = ((uint8_t *)uid)[5];

    const tusb_rhport_init_t dev_init = {
        .role = TUSB_ROLE_DEVICE,
        .speed = TUSB_SPEED_FULL,
    };

    tusb_init(0, &dev_init);

    uart_init(&uart2, &huart2);

    lwip_init();

    struct netif netif1 = {0};
    struct netif netif2 = {0};

    ppp_pcb *ppp = pppos_create(&netif1, uart_output, uart_link, &uart2);
    ppp_connect(ppp, 0);

    netif_usb = &netif2;

    const ip4_addr_t ipaddr = IPADDR4_INIT_BYTES(192, 168, 8, 1);
    const ip4_addr_t netmask = IPADDR4_INIT_BYTES(255, 255, 255, 0);

    netif_add(&netif2, &ipaddr, &netmask, NULL, NULL, netif_initialize, ethernet_input);
    netif_set_default(&netif2);
    netif_set_link_callback(&netif2, netif_link);
    netif_set_link_up(&netif2);
    while(!netif_is_up(&netif2)) {
    }

    dhcp_entry_t dhcp_entries[] = {
        {{0}, IPADDR4_INIT_BYTES(192, 168, 8, 2), 24 * 60 * 60},
    };

    const dhcp_config_t dhcp_config = {
        .router = IPADDR4_INIT_BYTES(0, 0, 0, 0),
        .port = 67,
        .dns = IPADDR4_INIT_BYTES(0, 0, 0, 0),
        .domain = NULL,
        .entries = dhcp_entries,
        .num_entry = TU_ARRAY_SIZE(dhcp_entries),
    };

    while(dhserv_init(&dhcp_config) != ERR_OK) {
    }

    cs43l22_init();

    struct rtp_pcb rtp;
    rtp_init(&rtp, rtp_recv, NULL);
    rtp_bind(&rtp, IP_ADDR_ANY, 5004);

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

    // result = wav_open(&wf, "bad_apple.wav", &wi);
    // while((result != FR_OK) || (wi.bits > 16)) {
    //     HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    // }

    // static FIL mp3_file;
    // static mp3_info_t mp3_info;
    // result = mp3_open(&mp3_file, "dywizjon_303.mp3", &mp3_info);
    // while(result != FR_OK) {
    //     HAL_GPIO_WritePin(GPIOD, GPIO_PIN_14, GPIO_PIN_SET);
    // }

    // remaining = wi.data_size;
    // fill_half(&dma_buf[0]);
    // fill_half(&dma_buf[HALF_SAMPLES]);

    // mp3_fill_half_on_decoder_stack(&mp3_info, &dma_buf[0]);
    // mp3_fill_half_on_decoder_stack(&mp3_info, &dma_buf[HALF_SAMPLES]);

    memset(dma_buf, 0, sizeof(dma_buf));

    HAL_I2S_Transmit_DMA(&hi2s3, (uint16_t *)dma_buf, HALF_SAMPLES * 2);

    HAL_GPIO_WritePin(GPIOD, GPIO_PIN_12, GPIO_PIN_SET);

    while(1) {
        // if(remaining > 0) {
        if(need_fill & 1) {
            need_fill &= ~1;
            // fill_half(&dma_buf[0]);
            // mp3_fill_half_on_decoder_stack(&mp3_info, &dma_buf[0]);
            opus_fill_half(&dma_buf[0]);
        }
        if(need_fill & 2) {
            need_fill &= ~2;
            // fill_half(&dma_buf[HALF_SAMPLES]);
            // mp3_fill_half_on_decoder_stack(&mp3_info, &dma_buf[HALF_SAMPLES]);
            opus_fill_half(&dma_buf[HALF_SAMPLES]);
        }
        // }

        opus_process_packet();
        uart_loop(&uart2, ppp);
        tud_task();
        sys_check_timeouts();
    }

    return 0;
}
