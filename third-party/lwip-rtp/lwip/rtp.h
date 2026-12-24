/**
 * @file
 * Real-time Transport Protocol (RTP) packet handling.
 *
 * This module handles RTP version 2 packets as specified by RFC 3550.
 * It does not provide RTCP, payload codecs, session negotiation, or UDP
 * transport management.
 */

/*
 * Copyright (c) 2026
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES ARE DISCLAIMED.
 */

#ifndef LWIP_HDR_RTP_H
#define LWIP_HDR_RTP_H

#include "lwip/arch.h"
#include "lwip/err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RTP_VERSION                 2U
#define RTP_HEADER_LEN              12U
#define RTP_MAX_CSRC_COUNT          15U
#define RTP_MAX_PAYLOAD_TYPE        127U

/** A parsed RTP packet. Pointers refer into the input packet buffer. */
struct rtp_packet {
  u8_t version;
  u8_t padding;
  u8_t extension;
  u8_t csrc_count;
  u8_t marker;
  u8_t payload_type;
  u16_t sequence_number;
  u32_t timestamp;
  u32_t ssrc;
  const u8_t *csrc_data;
  const u8_t *extension_data;
  u16_t extension_profile;
  u16_t extension_length; /* bytes, excluding the 4-byte extension header */
  const u8_t *payload;
  u16_t payload_length;
  u8_t padding_length;
};

/** Fields used to serialize an RTP packet. */
struct rtp_packet_info {
  u8_t padding;
  u8_t marker;
  u8_t payload_type;
  u8_t csrc_count;
  u16_t sequence_number;
  u32_t timestamp;
  u32_t ssrc;
  const u32_t *csrc;
  u16_t extension_profile;
  const u8_t *extension_data;
  u16_t extension_length; /* bytes; must be a multiple of four */
};

/** RFC 3550 Appendix A.1 sequence validation state. */
struct rtp_seq {
  u16_t max_seq;
  u32_t cycles;
  u32_t base_seq;
  u32_t bad_seq;
  u32_t probation;
  u32_t received;
  u32_t expected_prior;
  u32_t received_prior;
  u16_t min_sequential;
};

/** Parse and validate a complete RTP version 2 packet. */
err_t rtp_parse(struct rtp_packet *packet, const void *data, u16_t length);

/** Serialize an RTP header and payload into caller-provided storage. */
err_t rtp_build(void *data, u16_t capacity, const struct rtp_packet_info *info,
                const void *payload, u16_t payload_length,
                u16_t padding_length, u16_t *packet_length);

/** Initialize sequence validation. Values below 2 use the RFC default of 2. */
void rtp_seq_init(struct rtp_seq *seq, u16_t min_sequential);

/** Update sequence validation; returns 1 for accepted packets, 0 otherwise. */
u8_t rtp_seq_update(struct rtp_seq *seq, u16_t sequence_number);

/** Return the RFC 3550 interval fraction lost in 8-bit fixed point. */
u8_t rtp_seq_fraction_lost(struct rtp_seq *seq);

#ifdef __cplusplus
}
#endif

#endif /* LWIP_HDR_RTP_H */
