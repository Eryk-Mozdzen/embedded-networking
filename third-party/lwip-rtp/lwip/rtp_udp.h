/**
 * @file
 * RTP-over-UDP session API for lwIP's raw UDP interface.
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

#ifndef LWIP_HDR_RTP_UDP_H
#define LWIP_HDR_RTP_UDP_H

#include "lwip/opt.h"

#if LWIP_UDP

#include "lwip/ip_addr.h"
#include "lwip/udp.h"
#include "lwip/rtp.h"

#ifdef __cplusplus
extern "C" {
#endif

struct rtp_pcb;

/** RTP receive callback. Packet data points into an lwIP pbuf and remains valid
 * only until this callback returns. */
typedef void (*rtp_recv_fn)(void *arg, struct rtp_pcb *pcb,
                            const struct rtp_packet *packet,
                            const ip_addr_t *addr, u16_t port);

/** lwIP UDP wrapper for one RTP flow. Allocate this structure in application
 * storage and initialize it with rtp_init(). */
struct rtp_pcb {
  struct udp_pcb *udp;
  rtp_recv_fn recv;
  void *recv_arg;
};

/** Initialize a session and create its underlying UDP PCB. Outgoing RTP packets
 * are built in a PBUF_RAM pbuf; incoming chained pbufs are coalesced only when
 * necessary. Pass a NULL callback for send-only sessions.
 * Call from lwIP's required core context, just like udp_new()/udp_recv(). */
err_t rtp_init(struct rtp_pcb *pcb, rtp_recv_fn recv, void *recv_arg);

/** Remove the session and its UDP PCB. Safe to call with an initialized PCB. */
void rtp_remove(struct rtp_pcb *pcb);

/** Bind the RTP session's local UDP address and port. */
err_t rtp_bind(struct rtp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port);

/** Connect the underlying UDP PCB to a default peer. */
err_t rtp_connect(struct rtp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port);

/** Disconnect the default UDP peer without removing the session. */
void rtp_disconnect(struct rtp_pcb *pcb);

/** Send an RTP packet to the connected UDP peer. */
err_t rtp_send(struct rtp_pcb *pcb, const struct rtp_packet_info *info,
               const void *payload, u16_t payload_length,
               u16_t padding_length);

/** Send an RTP packet to an explicit UDP peer. */
err_t rtp_sendto(struct rtp_pcb *pcb, const struct rtp_packet_info *info,
                 const void *payload, u16_t payload_length,
                 u16_t padding_length, const ip_addr_t *addr, u16_t port);

#ifdef __cplusplus
}
#endif

#endif /* LWIP_UDP */
#endif /* LWIP_HDR_RTP_UDP_H */
