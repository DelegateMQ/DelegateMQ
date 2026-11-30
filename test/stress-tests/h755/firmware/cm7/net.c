/// @file net.c
/// Pumptron on the NUCLEO-H755ZI-Q, Cortex-M7: lwIP over the board's Ethernet,
/// its address from DHCP.

#include "net.h"
#include "ethernetif.h"
#include "lwip/tcpip.h"
#include "lwip/netifapi.h"
#include "lwip/dhcp.h"
#include "lwip/ip4_addr.h"
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"
#include <stdio.h>

static struct netif s_netif;
static SemaphoreHandle_t s_ready;
static char s_address[16] = "0.0.0.0";

static void OnTcpipReady(void* arg)
{
    (void)arg;
    xSemaphoreGive(s_ready);
}

static void OnStatus(struct netif* netif)
{
    // In the tcpip thread (the core lock held), on every change: the address
    // DHCP gave, or none
    ip4addr_ntoa_r(netif_ip4_addr(netif), s_address, sizeof s_address);
}

static int HasAddress(void)
{
    LOCK_TCPIP_CORE();
    const int has = dhcp_supplied_address(&s_netif);
    UNLOCK_TCPIP_CORE();
    return has;
}

int NetStart(uint32_t timeoutMs)
{
    s_ready = xSemaphoreCreateBinary();
    configASSERT(s_ready);
    tcpip_init(OnTcpipReady, NULL);
    xSemaphoreTake(s_ready, portMAX_DELAY);

    netifapi_netif_add(&s_netif, NULL, NULL, NULL, NULL, ethernetif_init, tcpip_input);
    netifapi_netif_set_default(&s_netif);
    LOCK_TCPIP_CORE();
    netif_set_status_callback(&s_netif, OnStatus);
    UNLOCK_TCPIP_CORE();
    ethernetif_start_link_task(&s_netif);
    netifapi_dhcp_start(&s_netif);

    printf("Ethernet: MAC %02x:%02x:%02x:%02x:%02x:%02x; DHCP...\n",
           s_netif.hwaddr[0], s_netif.hwaddr[1], s_netif.hwaddr[2],
           s_netif.hwaddr[3], s_netif.hwaddr[4], s_netif.hwaddr[5]);

    for (uint32_t waited = 0; waited < timeoutMs; waited += 100) {
        if (HasAddress())
            return 1;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return HasAddress();
}

void NetGetAddress(char* buf, size_t size)
{
    if (size == 0)
        return;
    LOCK_TCPIP_CORE();
    snprintf(buf, size, "%s", s_address);
    UNLOCK_TCPIP_CORE();
}
