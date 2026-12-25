#ifndef LWIPOPTS_H
#define LWIPOPTS_H

#define NO_SYS                       1
#define MEM_ALIGNMENT                4
#define MEM_SIZE                     (12 * 1024)
#define LWIP_RAW                     0
#define LWIP_NETCONN                 0
#define LWIP_SOCKET                  0
#define LWIP_DHCP                    0
#define LWIP_ICMP                    1
#define LWIP_UDP                     1
#define LWIP_TCP                     1
#define LWIP_HTTPD_CUSTOM_FILES      1
#define LWIP_HTTPD_DYNAMIC_HEADERS   1
#define LWIP_HTTPD_DYNAMIC_FILE_READ 1
#define LWIP_HTTPD_FILE_EXTENSION    1
#define LWIP_HTTPD_SUPPORT_POST      1
#define LWIP_IPV4                    1
#define LWIP_SINGLE_NETIF            0
#define LWIP_IPV6                    0
#define ETH_PAD_SIZE                 0
#define LWIP_IP_ACCEPT_UDP_PORT(p)   1

#define MEMP_NUM_TCP_PCB 8
#define MEMP_NUM_TCP_SEG 128
#define MEMP_NUM_PPP_PCB 1
#define TCP_MSS          1400
#define TCP_WND          (4 * TCP_MSS)
#define TCP_SND_BUF      (4 * TCP_MSS)
#define TCP_SND_QUEUELEN ((2 * TCP_SND_BUF) / TCP_MSS)

#define HTTPD_LIMIT_SENDING_TO_2MSS 0
#define HTTPD_MAX_WRITE_LEN(pcb)    1024

#define LWIP_NETIF_LINK_CALLBACK 1

#define PPP_SUPPORT   1
#define PPPOS_SUPPORT 1

#define PBUF_POOL_SIZE 8

#define LWIP_MULTICAST_PING           1
#define LWIP_BROADCAST_PING           1
#define LWIP_IPV6_MLD                 0
#define LWIP_IPV6_SEND_ROUTER_SOLICIT 0

#endif
