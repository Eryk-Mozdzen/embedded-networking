#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <lwip/rtp_udp.h>
#include <opus.h>

#include "audio.h"

#define MAX_PACKET_SIZE 512

#define SRC_RTP_IP                 IP_ADDR_ANY
#define SRC_RTP_PORT               5004
#define SRC_RTP_PAYLOAD_TYPE       96
#define SRC_RTP_PACKET_QUEUE_SIZE  3
#define SRC_OPUS_RATE              8000
#define SRC_OPUS_CHANNELS          1
#define SRC_OPUS_MAX_FRAME_SAMPLES 960

#define SINK_RTP_PAYLOAD_TYPE   96
#define SINK_RTP_SSRC           0xDEADBEEF
#define SINK_OPUS_APPLICATION   OPUS_APPLICATION_RESTRICTED_LOWDELAY
#define SINK_OPUS_RATE          8000
#define SINK_OPUS_CHANNELS      1
#define SINK_OPUS_FRAME_SAMPLES 160

typedef struct {
    uint8_t data[MAX_PACKET_SIZE];
    uint32_t length;
} packet_t;

typedef struct {
    OpusDecoder *decoder;
    int16_t pcm[SRC_OPUS_CHANNELS * SRC_OPUS_MAX_FRAME_SAMPLES];

    packet_t packets[SRC_RTP_PACKET_QUEUE_SIZE];
    volatile uint8_t packet_head;
    volatile uint8_t packet_tail;

    struct rtp_pcb rtp;
} src_stream_t;

typedef struct {
    OpusEncoder *encoder;
    packet_t packet;
    int16_t pcm[SRC_OPUS_CHANNELS * SRC_OPUS_MAX_FRAME_SAMPLES];
    uint32_t pcm_length;

    struct rtp_pcb rtp;
    uint32_t rtp_timestamp;
    uint16_t rtp_sequence_number;
} sink_stream_t;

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
    uint8_t next = (uint8_t)((head + 1U) % SRC_RTP_PACKET_QUEUE_SIZE);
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
                                   SRC_OPUS_MAX_FRAME_SAMPLES, 0);

    data->packet_tail = (uint8_t)((tail + 1U) % SRC_RTP_PACKET_QUEUE_SIZE);

    if((frames > 0) && (frames <= SRC_OPUS_MAX_FRAME_SAMPLES)) {
        fifo_write(audio_dev_get_fifo(AUDIO_DEV_OUT), (uint8_t *)data->pcm,
                   SRC_OPUS_CHANNELS * frames * sizeof(int16_t));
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
    memset(data, 0, sizeof(*data));

    data->decoder = opus_decoder_create(SRC_OPUS_RATE, SRC_OPUS_CHANNELS, NULL);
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

static bool sink_process(void *user) {
    sink_stream_t *data = user;

    while(fifo_size(audio_dev_get_fifo(AUDIO_DEV_IN)) > 0) {
        int16_t pcm;
        while((data->pcm_length < SINK_OPUS_FRAME_SAMPLES) &&
              fifo_read(audio_dev_get_fifo(AUDIO_DEV_IN), &pcm, sizeof(pcm))) {
            data->pcm[data->pcm_length] = pcm;
            data->pcm_length++;
        }

        if(data->pcm_length >= SINK_OPUS_FRAME_SAMPLES) {
            data->pcm_length = 0;

            const int packet_length = opus_encode(data->encoder, data->pcm, SINK_OPUS_FRAME_SAMPLES,
                                                  data->packet.data, MAX_PACKET_SIZE);

            if(packet_length > 0) {
                const struct rtp_packet_info info = {
                    .payload_type = SINK_RTP_PAYLOAD_TYPE,
                    .timestamp = data->rtp_timestamp,
                    .sequence_number = data->rtp_sequence_number,
                    .ssrc = SINK_RTP_SSRC,
                };
                rtp_send(&data->rtp, &info, data->packet.data, packet_length, 0);
                data->rtp_sequence_number++;
                data->rtp_timestamp += SINK_OPUS_FRAME_SAMPLES;
            }
        }
    }

    return false;
}

static void sink_destroy(void *user) {
    sink_stream_t *data = user;
    rtp_remove(&data->rtp);
    opus_encoder_destroy(data->encoder);
    free(data);
}

audio_proc_t *audio_proc_create_sink_stream(const uint8_t ip1,
                                            const uint8_t ip2,
                                            const uint8_t ip3,
                                            const uint8_t ip4,
                                            const uint16_t port) {
    sink_stream_t *data = malloc(sizeof(sink_stream_t));
    if(data == NULL) {
        return NULL;
    }

    data->encoder =
        opus_encoder_create(SINK_OPUS_RATE, SINK_OPUS_CHANNELS, SINK_OPUS_APPLICATION, NULL);
    if(data->encoder == NULL) {
        free(data);
        return NULL;
    }

    if(opus_encoder_ctl(data->encoder, OPUS_RESET_STATE) != OPUS_OK) {
        opus_encoder_destroy(data->encoder);
        free(data);
        return NULL;
    }

    ip4_addr_t destination;
    IP4_ADDR(&destination, ip1, ip2, ip3, ip4);

    rtp_init(&data->rtp, NULL, NULL);
    rtp_connect(&data->rtp, &destination, port);

    audio_proc_t *proc = audio_proc_create(sink_process, sink_destroy, data);
    if(proc == NULL) {
        rtp_remove(&data->rtp);
        opus_encoder_destroy(data->encoder);
        free(data);
        return NULL;
    }

    audio_dev_set_rate(AUDIO_DEV_IN, AUDIO_RATE_8);

    return proc;
}
