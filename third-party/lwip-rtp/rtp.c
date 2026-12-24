/**
 * @file
 * Real-time Transport Protocol (RTP) packet handling.
 */

#include "lwip/rtp.h"
#include "lwip/def.h"
#include "lwip/err.h"

#include <string.h>

#define RTP_SEQ_MOD             65536U
#define RTP_MAX_DROPOUT         3000U
#define RTP_MAX_MISORDER        100U
#define RTP_MIN_SEQUENTIAL      2U

static u16_t
rtp_read_u16(const u8_t *p)
{
  return (u16_t)(((u16_t)p[0] << 8) | p[1]);
}

static u32_t
rtp_read_u32(const u8_t *p)
{
  return ((u32_t)p[0] << 24) | ((u32_t)p[1] << 16) |
         ((u32_t)p[2] << 8) | (u32_t)p[3];
}

static void
rtp_write_u16(u8_t *p, u16_t value)
{
  p[0] = (u8_t)(value >> 8);
  p[1] = (u8_t)value;
}

static void
rtp_write_u32(u8_t *p, u32_t value)
{
  p[0] = (u8_t)(value >> 24);
  p[1] = (u8_t)(value >> 16);
  p[2] = (u8_t)(value >> 8);
  p[3] = (u8_t)value;
}

err_t
rtp_parse(struct rtp_packet *packet, const void *data, u16_t length)
{
  const u8_t *bytes = (const u8_t *)data;
  u8_t cc;
  u16_t offset;
  u16_t extension_words;
  u16_t padding_length = 0;

  if ((packet == NULL) || (data == NULL) || (length < RTP_HEADER_LEN)) {
    return ERR_ARG;
  }
  if ((bytes[0] >> 6) != RTP_VERSION) {
    return ERR_VAL;
  }

  cc = (u8_t)(bytes[0] & 0x0fU);
  offset = (u16_t)(RTP_HEADER_LEN + ((u16_t)cc * 4U));
  if (length < offset) {
    return ERR_VAL;
  }

  packet->version = (u8_t)(bytes[0] >> 6);
  packet->padding = (u8_t)((bytes[0] >> 5) & 1U);
  packet->extension = (u8_t)((bytes[0] >> 4) & 1U);
  packet->csrc_count = cc;
  packet->marker = (u8_t)(bytes[1] >> 7);
  packet->payload_type = (u8_t)(bytes[1] & RTP_MAX_PAYLOAD_TYPE);
  packet->sequence_number = rtp_read_u16(bytes + 2);
  packet->timestamp = rtp_read_u32(bytes + 4);
  packet->ssrc = rtp_read_u32(bytes + 8);
  packet->csrc_data = bytes + RTP_HEADER_LEN;
  packet->extension_data = NULL;
  packet->extension_profile = 0;
  packet->extension_length = 0;
  packet->padding_length = 0;

  if (packet->extension) {
    if (length < (u16_t)(offset + 4U)) {
      return ERR_VAL;
    }
    packet->extension_profile = rtp_read_u16(bytes + offset);
    extension_words = rtp_read_u16(bytes + offset + 2U);
    if (extension_words > ((u16_t)(length - offset - 4U) / 4U)) {
      return ERR_VAL;
    }
    packet->extension_length = (u16_t)(extension_words * 4U);
    packet->extension_data = bytes + offset + 4U;
    offset = (u16_t)(offset + 4U + packet->extension_length);
  }

  if (packet->padding) {
    padding_length = bytes[length - 1U];
    if ((padding_length == 0U) || (padding_length > (u16_t)(length - offset))) {
      return ERR_VAL;
    }
  }
  packet->padding_length = (u8_t)padding_length;
  packet->payload = bytes + offset;
  packet->payload_length = (u16_t)(length - offset - padding_length);
  return ERR_OK;
}

err_t
rtp_build(void *data, u16_t capacity, const struct rtp_packet_info *info,
          const void *payload, u16_t payload_length,
          u16_t padding_length, u16_t *packet_length)
{
  u8_t *bytes = (u8_t *)data;
  u16_t offset;
  u16_t total;
  u32_t total_length;
  u8_t i;

  if ((data == NULL) || (info == NULL) || (packet_length == NULL) ||
      ((payload == NULL) && (payload_length != 0U)) ||
      (info->payload_type > RTP_MAX_PAYLOAD_TYPE) ||
      (info->csrc_count > RTP_MAX_CSRC_COUNT) ||
      ((info->csrc_count != 0U) && (info->csrc == NULL)) ||
      ((info->extension_length != 0U) && (info->extension_data == NULL)) ||
      ((info->extension_length & 3U) != 0U) ||
      (padding_length > 255U)) {
    return ERR_ARG;
  }

  offset = (u16_t)(RTP_HEADER_LEN + ((u16_t)info->csrc_count * 4U));
  if ((info->extension_length != 0U) || (info->extension_data != NULL)) {
    if ((u32_t)offset + 4U + info->extension_length > 0xffffU) {
      return ERR_BUF;
    }
    offset = (u16_t)(offset + 4U + info->extension_length);
  }
  total_length = (u32_t)offset + payload_length + padding_length;
  if ((total_length > 0xffffU) || (total_length > capacity)) {
    return ERR_BUF;
  }
  total = (u16_t)total_length;

  bytes[0] = (u8_t)((RTP_VERSION << 6) | ((padding_length != 0U) ? 0x20U : 0U) |
                    ((info->extension_length != 0U || info->extension_data != NULL) ? 0x10U : 0U) |
                    info->csrc_count);
  bytes[1] = (u8_t)((info->marker ? 0x80U : 0U) | info->payload_type);
  rtp_write_u16(bytes + 2, info->sequence_number);
  rtp_write_u32(bytes + 4, info->timestamp);
  rtp_write_u32(bytes + 8, info->ssrc);
  for (i = 0; i < info->csrc_count; i++) {
    rtp_write_u32(bytes + RTP_HEADER_LEN + ((u16_t)i * 4U), info->csrc[i]);
  }

  offset = (u16_t)(RTP_HEADER_LEN + ((u16_t)info->csrc_count * 4U));
  if ((info->extension_length != 0U) || (info->extension_data != NULL)) {
    rtp_write_u16(bytes + offset, info->extension_profile);
    rtp_write_u16(bytes + offset + 2U, (u16_t)(info->extension_length / 4U));
    if (info->extension_length != 0U) {
      MEMCPY(bytes + offset + 4U, info->extension_data, info->extension_length);
    }
    offset = (u16_t)(offset + 4U + info->extension_length);
  }
  if (payload_length != 0U) {
    MEMCPY(bytes + offset, payload, payload_length);
  }
  if (padding_length != 0U) {
    memset(bytes + offset + payload_length, 0, padding_length);
    bytes[total - 1U] = (u8_t)padding_length;
  }
  *packet_length = total;
  return ERR_OK;
}

void
rtp_seq_init(struct rtp_seq *seq, u16_t min_sequential)
{
  if (seq != NULL) {
    memset(seq, 0, sizeof(*seq));
    seq->min_sequential = (min_sequential < RTP_MIN_SEQUENTIAL) ?
                          RTP_MIN_SEQUENTIAL : min_sequential;
    seq->probation = (u32_t)(seq->min_sequential - 1U);
    seq->bad_seq = RTP_SEQ_MOD + 1U;
  }
}

static void
rtp_seq_init_seq(struct rtp_seq *seq, u16_t sequence_number)
{
  seq->base_seq = sequence_number;
  seq->max_seq = sequence_number;
  seq->bad_seq = RTP_SEQ_MOD + 1U;
  seq->cycles = 0;
  seq->received = 0;
  seq->received_prior = 0;
  seq->expected_prior = 0;
}

u8_t
rtp_seq_update(struct rtp_seq *seq, u16_t sequence_number)
{
  u16_t delta;
  if (seq == NULL) {
    return 0;
  }
  if (seq->probation != 0U) {
    if (sequence_number == (u16_t)(seq->max_seq + 1U)) {
      seq->probation--;
      seq->max_seq = sequence_number;
      if (seq->probation == 0U) {
        rtp_seq_init_seq(seq, (u16_t)(sequence_number - (seq->min_sequential - 1U)));
        seq->received++;
        return 1;
      }
    } else {
      seq->probation = RTP_MIN_SEQUENTIAL - 1U;
      seq->max_seq = sequence_number;
    }
    return 0;
  }

  delta = (u16_t)(sequence_number - seq->max_seq);
  if (delta < RTP_MAX_DROPOUT) {
    if (sequence_number < seq->max_seq) {
      seq->cycles += RTP_SEQ_MOD;
    }
    seq->max_seq = sequence_number;
  } else if (delta <= (u16_t)(RTP_SEQ_MOD - RTP_MAX_MISORDER)) {
    if ((u32_t)sequence_number == seq->bad_seq) {
      rtp_seq_init_seq(seq, sequence_number);
    } else {
      seq->bad_seq = ((u32_t)sequence_number + 1U) & 0xffffU;
      return 0;
    }
  }
  seq->received++;
  return 1;
}

u8_t
rtp_seq_fraction_lost(struct rtp_seq *seq)
{
  u32_t expected;
  u32_t expected_interval;
  u32_t received_interval;
  u32_t lost_interval;

  if (seq == NULL) {
    return 0;
  }
  expected = seq->cycles + seq->max_seq - seq->base_seq + 1U;
  expected_interval = expected - seq->expected_prior;
  seq->expected_prior = expected;
  received_interval = seq->received - seq->received_prior;
  seq->received_prior = seq->received;
  if ((expected_interval == 0U) || (received_interval >= expected_interval)) {
    return 0;
  }
  lost_interval = expected_interval - received_interval;
  return (u8_t)((lost_interval << 8) / expected_interval);
}
