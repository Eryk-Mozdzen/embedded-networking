/* Minimal lwIP configuration for the Unix TAP based RTP example. */
#ifndef LWIPOPTS_H
#define LWIPOPTS_H

#define NO_SYS                          1
#define LWIP_IPV4                       1
#define LWIP_IPV6                       0
#define LWIP_UDP                        1
#define LWIP_TCP                        0
#define LWIP_RAW                        0
#define LWIP_SOCKET                     0
#define LWIP_NETCONN                    0
#define LWIP_DHCP                       0
#define LWIP_DNS                        0
#define LWIP_IGMP                       0
#define LWIP_NETIF_API                  0
#define LWIP_NETIF_LOOPBACK             0
#define LWIP_ARP                        1
#define LWIP_ETHERNET                   1
#define ETHARP_SUPPORT_STATIC_ENTRIES   1
#define IP_REASSEMBLY                   0
#define IP_FRAG                         0
#define SYS_LIGHTWEIGHT_PROT            0
#define LWIP_TIMERS                     1
#define MEM_SIZE                        16384
#define MEMP_NUM_UDP_PCB                4
#define MEMP_NUM_SYS_TIMEOUT            8

#endif /* LWIPOPTS_H */
