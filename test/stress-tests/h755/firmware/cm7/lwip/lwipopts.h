/// @file lwipopts.h
/// Pumptron on the NUCLEO-H755ZI-Q, Cortex-M7: lwIP 2.2 over the board's
/// Ethernet (ethernetif.c), with FreeRTOS (lwIP's tcpip thread) and the BSD
/// socket API, which DelegateMQ's ArmLwipUdpTransport uses. UDP only: the
/// GUI link, dmq-spy and dmq-monitor are all UDP. DHCP for the address.

#ifndef PUMPTRON_LWIPOPTS_H
#define PUMPTRON_LWIPOPTS_H

// OS
#define NO_SYS                          0
#define SYS_LIGHTWEIGHT_PROT            1
#define LWIP_TCPIP_CORE_LOCKING         1
#define TCPIP_THREAD_NAME               "tcpip"
#define TCPIP_THREAD_STACKSIZE          1024        // words (FreeRTOS)
#define TCPIP_THREAD_PRIO               5
#define TCPIP_MBOX_SIZE                 32
#define DEFAULT_THREAD_STACKSIZE        512
#define DEFAULT_UDP_RECVMBOX_SIZE       32
#define DEFAULT_ACCEPTMBOX_SIZE         4
#define DEFAULT_TCP_RECVMBOX_SIZE       4

// APIs: sockets (and netconn under them), netifapi for the link task
#define LWIP_SOCKET                     1
#define LWIP_NETCONN                    1
#define LWIP_NETIF_API                  1
#define LWIP_COMPAT_SOCKETS             1
// No read()/write()/close() macros: they'd rename every read and write member
// (Pumptron's messages have them). DelegateMQ's transport calls lwip_*() anyway.
#define LWIP_POSIX_SOCKETS_IO_NAMES     0
#define LWIP_SO_RCVTIMEO                1           // ArmLwipUdpTransport needs it
#define LWIP_SO_SNDTIMEO                1
#define LWIP_SOCKET_SELECT              1

// Protocols
#define LWIP_IPV4                       1
#define LWIP_IPV6                       0
#define LWIP_ARP                        1
#define LWIP_ICMP                       1
#define LWIP_UDP                        1
#define LWIP_TCP                        0
#define LWIP_DHCP                       1
#define LWIP_DNS                        0
#define LWIP_IGMP                       1           // multicast (dmq-monitor's group)
#define LWIP_NETIF_LINK_CALLBACK        1
#define LWIP_NETIF_STATUS_CALLBACK      1
#define LWIP_NETIF_HOSTNAME             1
#define ETH_PAD_SIZE                    0

// Memory: heap for outgoing packets, pools for the rest. Received frames use
// ethernetif.c's own pool (zero copy), so few PBUF_POOL buffers.
#define MEM_ALIGNMENT                   4
#define MEM_SIZE                        (48 * 1024)
#define MEMP_NUM_PBUF                   32
#define MEMP_NUM_UDP_PCB                12
#define MEMP_NUM_NETCONN                12
#define MEMP_NUM_NETBUF                 32
#define MEMP_NUM_TCPIP_MSG_INPKT        32
#define MEMP_NUM_SYS_TIMEOUT            (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 4)
#define PBUF_POOL_SIZE                  8
#define PBUF_POOL_BUFSIZE               1536
#define LWIP_SUPPORT_CUSTOM_PBUF        1

// The H7's Ethernet MAC inserts and checks the IP, UDP and TCP checksums.
// ICMP's lwIP computes, as in ST's lwIP examples for this MAC.
#define CHECKSUM_GEN_IP                 0
#define CHECKSUM_GEN_UDP                0
#define CHECKSUM_GEN_TCP                0
#define CHECKSUM_GEN_ICMP               1
#define CHECKSUM_CHECK_IP               0
#define CHECKSUM_CHECK_UDP              0
#define CHECKSUM_CHECK_TCP              0
#define CHECKSUM_CHECK_ICMP             0

#define LWIP_STATS                      0
#define LWIP_DEBUG                      0

#endif // PUMPTRON_LWIPOPTS_H
