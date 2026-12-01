cmake_minimum_required(VERSION 3.16)
project(lwip_rtp_linux_example C)

find_package(Threads REQUIRED)

get_filename_component(LWIP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../lwip" ABSOLUTE)
set(LWIP_CORE "${LWIP_ROOT}/src/core")
set(LWIP_IPV4 "${LWIP_CORE}/ipv4")
set(LWIP_UNIX "${LWIP_ROOT}/contrib/ports/unix")

# Build the small IPv4/ARP/UDP core needed by this example together with the
# official Unix port's TAP interface and NO_SYS platform support.
add_executable(rtp_lwip_linux
  rtp_lwip_linux.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../../rtp.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../../rtp_udp.c
  ${LWIP_CORE}/init.c
  ${LWIP_CORE}/def.c
  ${LWIP_CORE}/inet_chksum.c
  ${LWIP_CORE}/ip.c
  ${LWIP_CORE}/mem.c
  ${LWIP_CORE}/memp.c
  ${LWIP_CORE}/netif.c
  ${LWIP_CORE}/pbuf.c
  ${LWIP_CORE}/stats.c
  ${LWIP_CORE}/sys.c
  ${LWIP_CORE}/timeouts.c
  ${LWIP_CORE}/udp.c
  ${LWIP_ROOT}/src/netif/ethernet.c
  ${LWIP_IPV4}/etharp.c
  ${LWIP_IPV4}/icmp.c
  ${LWIP_IPV4}/ip4.c
  ${LWIP_IPV4}/ip4_addr.c
  ${LWIP_UNIX}/port/sys_arch.c
  ${LWIP_UNIX}/port/netif/tapif.c
)

target_include_directories(rtp_lwip_linux PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/../..
  ${LWIP_ROOT}/src/include
  ${LWIP_ROOT}/contrib
  ${LWIP_UNIX}/port/include
)
target_link_libraries(rtp_lwip_linux PRIVATE Threads::Threads)
target_compile_options(rtp_lwip_linux PRIVATE -Wall -Wextra -Wpedantic)
