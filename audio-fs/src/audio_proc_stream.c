#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <opus.h>
#include <rtp_udp.h>

#include "audio.h"

#define MAX_PACKET_SIZE 512

#define SRC_RTP_IP            IP_ADDR_ANY
#define SRC_RTP_PORT          5004
#define SRC_RTP_PAYLOAD_TYPE  96
#define SRC_PACKET_QUEUE_SIZE 3
#define SRC_RATE              8000
#define SRC_CHANNELS          1
#define SRC_MAX_FRAME_SAMPLES 960

typedef struct {
    uint8_t data[MAX_PACKET_SIZE];
    uint16_t length;
} packet_t;

typedef struct {
    OpusDecoder *decoder;
    int16_t pcm[SRC_CHANNELS * SRC_MAX_FRAME_SAMPLES];

    packet_t packets[SRC_PACKET_QUEUE_SIZE];
    volatile uint8_t packet_head;
    volatile uint8_t packet_tail;

    struct rtp_pcb rtp;
} src_stream_t;

static void src_rtp_recv(void *arg,
                         struct rtp_pcb *pcb,
                         const struct rtp_packet *packet,
                         const ip_addr_t *addr,
                         u16_t port) {
    (void)pcb;
    (void)addr;
    (void)port;

    src_stream_t *data = arg;

    if((packet->payload_type != SRC_RTP_PAYLOAD_TYPE) || (packet->payload_length == 0) ||
       (packet->payload_length > MAX_PACKET_SIZE)) {
        return;
    }

    uint8_t head = data->packet_head;
    uint8_t next = (uint8_t)((head + 1U) % SRC_PACKET_QUEUE_SIZE);
    if(next == data->packet_tail) {
        return;
    }

    data->packets[head].length = packet->payload_length;
    memcpy(data->packets[head].data, packet->payload, packet->payload_length);
    data->packet_head = next;
}

static bool src_process(void *user) {
    src_stream_t *data = user;

    uint8_t tail = data->packet_tail;
    if(tail == data->packet_head) {
        return false;
    }

    packet_t *packet = &data->packets[tail];

    const int frames = opus_decode(data->decoder, packet->data, packet->length, data->pcm,
                                   SRC_MAX_FRAME_SAMPLES, 0);

    data->packet_tail = (uint8_t)((tail + 1U) % SRC_PACKET_QUEUE_SIZE);

    if((frames > 0) && (frames <= SRC_MAX_FRAME_SAMPLES)) {
        fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), (uint8_t *)data->pcm,
                   SRC_CHANNELS * frames * sizeof(int16_t));
    }

    return false;
}

static void src_destroy(void *user) {
    src_stream_t *data = user;
    rtp_remove(&data->rtp);
    opus_decoder_destroy(data->decoder);
    free(data);
}

audio_proc_t *audio_proc_create_src_stream() {
    src_stream_t *data = malloc(sizeof(src_stream_t));
    if(data == NULL) {
        return NULL;
    }

    data->decoder = opus_decoder_create(SRC_RATE, SRC_CHANNELS, NULL);
    if(data->decoder == NULL) {
        free(data);
        return NULL;
    }

    if(opus_decoder_ctl(data->decoder, OPUS_RESET_STATE) != OPUS_OK) {
        opus_decoder_destroy(data->decoder);
        free(data);
        return NULL;
    }

    rtp_init(&data->rtp, src_rtp_recv, data);
    rtp_bind(&data->rtp, IP_ADDR_ANY, SRC_RTP_PORT);

    audio_proc_t *proc = audio_proc_create(src_process, src_destroy, data);
    if(proc == NULL) {
        rtp_remove(&data->rtp);
        opus_decoder_destroy(data->decoder);
        free(data);
        return NULL;
    }

    audio_dev_set_rate(AUDIO_DEV_OUT, AUDIO_RATE_8);

    return proc;
}
