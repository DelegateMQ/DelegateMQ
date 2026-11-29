/// @file ethernetif.h
/// Pumptron on the NUCLEO-H755ZI-Q, Cortex-M7: lwIP's network interface over
/// the STM32H7 Ethernet MAC and the board's LAN8742 PHY (RMII).

#ifndef PUMPTRON_ETHERNETIF_H
#define PUMPTRON_ETHERNETIF_H

#include "lwip/err.h"
#include "lwip/netif.h"

#ifdef __cplusplus
extern "C" {
#endif

/// netif_add()'s init function: the MAC, its DMA and the PHY. In lwIP's
/// tcpip thread (netif_add() through netifapi, or with the core lock held).
err_t ethernetif_init(struct netif* netif);

/// Start the task that follows the cable: it starts the MAC at the speed and
/// duplex the PHY negotiated and sets the link up, or sets it down when the
/// cable goes. DHCP follows the link. Once, after netif_add().
void ethernetif_start_link_task(struct netif* netif);

#ifdef __cplusplus
}
#endif

#endif // PUMPTRON_ETHERNETIF_H
