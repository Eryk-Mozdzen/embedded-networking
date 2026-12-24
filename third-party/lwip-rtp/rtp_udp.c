/**
 * @file
 * RTP-over-UDP session API for lwIP's raw UDP interface.
 */

#include "lwip/rtp_udp.h"

#if LWIP_UDP

#include "lwip/pbuf.h"

static void
rtp_udp_recv(void *arg, struct udp_pcb *udp, struct pbuf *p,
             const ip_addr_t *addr, u16_t port)
{
  struct rtp_pcb *pcb = (struct rtp_pcb *)arg;
  struct rtp_packet packet;
  ip_addr_t peer_addr;
  u16_t length;

  LWIP_UNUSED_ARG(udp);
  if ((pcb == NULL) || (p == NULL) || (addr == NULL)) {
    if (p != NULL) {
      pbuf_free(p);
    }
    return;
  }

  if (pcb->recv == NULL) {
    pbuf_free(p);
    return;
  }

  /* The UDP callback address may point into p, which coalescing can free. */
  ip_addr_copy(peer_addr, *addr);
  if (p->next != NULL) {
    p = pbuf_coalesce(p, PBUF_RAW);
    if (p->next != NULL) {
      pbuf_free(p);
      return;
    }
  }
  length = p->tot_len;
  if ((length < RTP_HEADER_LEN) || (p->len != length)) {
    pbuf_free(p);
    return;
  }
  if (rtp_parse(&packet, p->payload, length) == ERR_OK) {
    pcb->recv(pcb->recv_arg, pcb, &packet, &peer_addr, port);
  }
  pbuf_free(p);
}

err_t
rtp_init(struct rtp_pcb *pcb, rtp_recv_fn recv, void *recv_arg)
{
  if (pcb == NULL) {
    return ERR_ARG;
  }

  pcb->udp = udp_new();
  if (pcb->udp == NULL) {
    return ERR_MEM;
  }
  pcb->recv = recv;
  pcb->recv_arg = recv_arg;
  udp_recv(pcb->udp, rtp_udp_recv, pcb);
  return ERR_OK;
}

void
rtp_remove(struct rtp_pcb *pcb)
{
  if (pcb != NULL) {
    if (pcb->udp != NULL) {
      udp_recv(pcb->udp, NULL, NULL);
      udp_remove(pcb->udp);
    }
    pcb->udp = NULL;
    pcb->recv = NULL;
    pcb->recv_arg = NULL;
  }
}

err_t
rtp_bind(struct rtp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port)
{
  if ((pcb == NULL) || (pcb->udp == NULL)) {
    return ERR_ARG;
  }
  return udp_bind(pcb->udp, ipaddr, port);
}

err_t
rtp_connect(struct rtp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port)
{
  if ((pcb == NULL) || (pcb->udp == NULL) || (ipaddr == NULL)) {
    return ERR_ARG;
  }
  return udp_connect(pcb->udp, ipaddr, port);
}

void
rtp_disconnect(struct rtp_pcb *pcb)
{
  if ((pcb != NULL) && (pcb->udp != NULL)) {
    udp_disconnect(pcb->udp);
  }
}

static err_t
rtp_udp_send(struct rtp_pcb *pcb, const struct rtp_packet_info *info,
             const void *payload, u16_t payload_length,
             u16_t padding_length, const ip_addr_t *addr, u16_t port)
{
  struct pbuf *p;
  u16_t packet_length;
  u32_t capacity;
  err_t err;

  if ((pcb == NULL) || (pcb->udp == NULL) || (info == NULL)) {
    return ERR_ARG;
  }
  capacity = RTP_HEADER_LEN + ((u32_t)info->csrc_count * 4U) +
             payload_length + padding_length;
  if ((info->extension_length != 0U) || (info->extension_data != NULL)) {
    capacity += 4U + info->extension_length;
  }
  if (capacity > 0xffffU) {
    return ERR_BUF;
  }

  p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)capacity, PBUF_RAM);
  if (p == NULL) {
    return ERR_MEM;
  }
  if ((p->next != NULL) || (p->len != capacity)) {
    pbuf_free(p);
    return ERR_BUF;
  }
  err = rtp_build(p->payload, p->len, info, payload, payload_length,
                  padding_length, &packet_length);
  if (err == ERR_OK) {
    if (addr == NULL) {
      err = udp_send(pcb->udp, p);
    } else {
      err = udp_sendto(pcb->udp, p, addr, port);
    }
  }
  pbuf_free(p);
  return err;
}

err_t
rtp_send(struct rtp_pcb *pcb, const struct rtp_packet_info *info,
         const void *payload, u16_t payload_length, u16_t padding_length)
{
  return rtp_udp_send(pcb, info, payload, payload_length, padding_length,
                      NULL, 0);
}

err_t
rtp_sendto(struct rtp_pcb *pcb, const struct rtp_packet_info *info,
           const void *payload, u16_t payload_length, u16_t padding_length,
           const ip_addr_t *addr, u16_t port)
{
  if (addr == NULL) {
    return ERR_ARG;
  }
  return rtp_udp_send(pcb, info, payload, payload_length, padding_length,
                      addr, port);
}

#endif /* LWIP_UDP */
