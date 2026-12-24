/* RTP-over-UDP example using the official lwIP Unix TAP netif. */
#include "lwip/init.h"
#include "lwip/etharp.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/sys.h"
#include "lwip/timeouts.h"
#include "netif/tapif.h"
#include "lwip/rtp_udp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RTP_DEMO_COUNT 10U
#define RTP_DEMO_PAYLOAD_LEN 16U

static struct netif rtp_netif;
static struct rtp_pcb rtp_session;
static u16_t received_count;
static u16_t expected_count = RTP_DEMO_COUNT;
static int receive_failed;

static void rtp_receive(void *arg, struct rtp_pcb *pcb,
                        const struct rtp_packet *packet,
                        const ip_addr_t *addr, u16_t port);

static int
parse_port(const char *text, u16_t *port)
{
  char *end;
  unsigned long value;

  value = strtoul(text, &end, 10);
  if ((*text == '\0') || (*end != '\0') || (value == 0U) || (value > 65535U)) {
    return -1;
  }
  *port = (u16_t)value;
  return 0;
}

static int
parse_count(const char *text, u16_t *count)
{
  char *end;
  unsigned long value;

  value = strtoul(text, &end, 10);
  if ((*text == '\0') || (*end != '\0') || (value == 0U) || (value > 65535U)) {
    return -1;
  }
  *count = (u16_t)value;
  return 0;
}

static err_t
rtp_netif_setup(void)
{
  ip4_addr_t ipaddr;
  ip4_addr_t netmask;
  ip4_addr_t gateway;
  struct eth_addr gateway_mac = ETH_ADDR(0x02, 0x77, 0x00, 0x00, 0x00, 0x01);

  IP4_ADDR(&ipaddr, 10, 77, 0, 200);
  IP4_ADDR(&netmask, 255, 255, 255, 0);
  IP4_ADDR(&gateway, 10, 77, 0, 1);
  if (netif_add(&rtp_netif, &ipaddr, &netmask, &gateway, NULL,
                tapif_init, netif_input) == NULL) {
    return ERR_IF;
  }
  netif_set_default(&rtp_netif);
  netif_set_up(&rtp_netif);
  return etharp_add_static_entry(&gateway, &gateway_mac);
}

static err_t
rtp_session_setup(u16_t local_port, u8_t receive)
{
  ip_addr_t local_addr;
  err_t err;

  IP_ADDR4(&local_addr, 10, 77, 0, 200);
  if (receive) {
    err = rtp_init(&rtp_session, rtp_receive, NULL);
  } else {
    err = rtp_init(&rtp_session, NULL, NULL);
  }
  if (err != ERR_OK) {
    return err;
  }
  err = rtp_bind(&rtp_session, &local_addr, local_port);
  if (err != ERR_OK) {
    rtp_remove(&rtp_session);
  }
  return err;
}

static void
rtp_receive(void *arg, struct rtp_pcb *pcb, const struct rtp_packet *packet,
            const ip_addr_t *addr, u16_t port)
{
  u16_t i;

  LWIP_UNUSED_ARG(arg);
  LWIP_UNUSED_ARG(pcb);
  LWIP_UNUSED_ARG(addr);
  LWIP_UNUSED_ARG(port);
  if ((packet->payload_type != 96U) ||
      (packet->timestamp != ((u32_t)packet->sequence_number * 160U)) ||
      (packet->marker != (packet->sequence_number == 0U)) ||
      (packet->payload_length != RTP_DEMO_PAYLOAD_LEN)) {
    receive_failed = 1;
  } else {
    for (i = 0; i < RTP_DEMO_PAYLOAD_LEN; i++) {
      if (packet->payload[i] != (u8_t)(packet->sequence_number + i)) {
        receive_failed = 1;
        break;
      }
    }
  }
  if (receive_failed) {
    fprintf(stderr, "invalid RTP packet seq=%u\n", packet->sequence_number);
    return;
  }
  printf("lwIP received RTP seq=%u ts=%lu pt=%u marker=%u payload=%u bytes\n",
         packet->sequence_number, (unsigned long)packet->timestamp,
         packet->payload_type, packet->marker, packet->payload_length);
  received_count++;
}

static int
run_receiver(u16_t local_port, u16_t count)
{
  u32_t started;
  err_t err;

  expected_count = count;
  err = rtp_session_setup(local_port, 1);
  if (err != ERR_OK) {
    fprintf(stderr, "RTP session setup failed: %d\n", (int)err);
    return 1;
  }
  printf("lwIP RTP receiver ready at 10.77.0.200:%u\n", local_port);
  started = sys_now();
  while (received_count < expected_count) {
    (void)tapif_select(&rtp_netif);
    sys_check_timeouts();
    if ((u32_t)(sys_now() - started) > 30000U) {
      fprintf(stderr, "timed out receiving RTP (%u/%u packets)\n",
              received_count, expected_count);
      rtp_remove(&rtp_session);
      return 1;
    }
  }
  rtp_remove(&rtp_session);
  return receive_failed ? 1 : 0;
}

static int
run_sender(const char *destination, u16_t local_port, u16_t remote_port,
           u16_t count)
{
  ip4_addr_t gateway;
  ip_addr_t remote_addr;
  struct rtp_packet_info info;
  u16_t i;
  err_t err;

  if (!ipaddr_aton(destination, &remote_addr)) {
    fprintf(stderr, "invalid IPv4 destination: %s\n", destination);
    return 2;
  }
  err = rtp_session_setup(local_port, 0);
  if (err != ERR_OK) {
    fprintf(stderr, "RTP session setup failed: %d\n", (int)err);
    return 1;
  }
  /* Let the Linux bridge learn the lwIP TAP MAC before RTP sequence zero. */
  IP4_ADDR(&gateway, 10, 77, 0, 1);
  err = etharp_request(&rtp_netif, &gateway);
  if (err != ERR_OK) {
    fprintf(stderr, "initial ARP request failed: %d\n", (int)err);
    rtp_remove(&rtp_session);
    return 1;
  }
  (void)tapif_select(&rtp_netif);
  sys_check_timeouts();

  memset(&info, 0, sizeof(info));
  info.payload_type = 96;
  info.ssrc = 0x4c575250UL;
  for (i = 0; i < count; i++) {
    u8_t payload[RTP_DEMO_PAYLOAD_LEN];
    u16_t j;
    for (j = 0; j < RTP_DEMO_PAYLOAD_LEN; j++) {
      payload[j] = (u8_t)(i + j);
    }
    info.sequence_number = i;
    info.timestamp = (u32_t)i * 160U;
    info.marker = (i == 0U);
    err = rtp_sendto(&rtp_session, &info, payload, sizeof(payload), 0,
                     &remote_addr, remote_port);
    if (err != ERR_OK) {
      fprintf(stderr, "rtp_sendto failed: %d\n", (int)err);
      rtp_remove(&rtp_session);
      return 1;
    }
    printf("lwIP sent RTP seq=%u ts=%lu\n", info.sequence_number,
           (unsigned long)info.timestamp);
    /* The test netif installs a static neighbor for the host bridge. */
    sys_check_timeouts();
    usleep(20000);
  }
  rtp_remove(&rtp_session);
  return 0;
}

int
main(int argc, char **argv)
{
  u16_t local_port;
  u16_t remote_port;
  u16_t count;
  int result;

  (void)setvbuf(stdout, NULL, _IOLBF, 0);
  (void)setvbuf(stderr, NULL, _IOLBF, 0);

  if ((argc < 3) ||
      (strcmp(argv[1], "rx") != 0 && strcmp(argv[1], "tx") != 0)) {
    fprintf(stderr, "usage: %s rx LOCAL_PORT COUNT | tx IPv4 LOCAL_PORT REMOTE_PORT COUNT\n", argv[0]);
    return 2;
  }
  lwip_init();
  if (rtp_netif_setup() != ERR_OK) {
    fprintf(stderr, "failed to initialize lwIP TAP netif\n");
    return 1;
  }
  if (strcmp(argv[1], "rx") == 0) {
    if ((argc != 4) || (parse_port(argv[2], &local_port) != 0) ||
        (parse_count(argv[3], &count) != 0)) {
      fprintf(stderr, "invalid receiver arguments\n");
      return 2;
    }
    result = run_receiver(local_port, count);
  } else {
    if ((argc != 6) || (parse_port(argv[3], &local_port) != 0) ||
        (parse_port(argv[4], &remote_port) != 0) ||
        (parse_count(argv[5], &count) != 0)) {
      fprintf(stderr, "invalid sender arguments\n");
      return 2;
    }
    result = run_sender(argv[2], local_port, remote_port, count);
  }
  netif_remove(&rtp_netif);
  return result;
}
