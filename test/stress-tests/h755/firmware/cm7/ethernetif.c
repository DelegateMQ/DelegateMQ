/// @file ethernetif.c
/// Pumptron on the NUCLEO-H755ZI-Q, Cortex-M7: lwIP's network interface over
/// the STM32H7 Ethernet MAC (HAL ETH) and the board's LAN8742 PHY (RMII).
///
/// From ST's ethernetif.c for the NUCLEO-H723ZG (STM32CubeH7 V1.12.1,
/// Projects/NUCLEO-H723ZG/Applications/LwIP/LwIP_HTTP_Server_Socket_RTOS),
/// which has the same PHY and pins, with these changes:
/// - plain FreeRTOS semaphores and tasks instead of CMSIS-OS, and lwIP's own
///   FreeRTOS port (sys_arch) instead of ST's
/// - the DMA descriptors and the receive buffers are in RAM_ETH, the last
///   32 KB of AXI SRAM, which the MPU makes non-cacheable (system.c), instead
///   of fixed addresses in D2 SRAM: that SRAM is the Cortex-M4's
/// - outgoing frames come from lwIP's heap and from the caller's buffers in
///   cached RAM, so low_level_output() cleans them from the data cache before
///   the DMA reads them
/// - a MAC address from the chip's unique ID, locally administered
///
/// Zero copy both ways: a received frame stays in the buffer the DMA wrote
/// (a custom pbuf from RX_POOL) until lwIP frees it; a sent pbuf is
/// referenced until the DMA is done with it (HAL_ETH_TxFreeCallback()).

#include "ethernetif.h"
#include "stm32h7xx_hal.h"
#include "lan8742.h"
#include "lwip/opt.h"
#include "lwip/pbuf.h"
#include "lwip/memp.h"
#include "lwip/netifapi.h"
#include "lwip/tcpip.h"
#include "netif/etharp.h"
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"
#include <string.h>
#include <stdio.h>

#define IFNAME0 'e'
#define IFNAME1 't'

#define ETH_RX_BUFFER_SIZE  1536U
#define ETH_RX_BUFFER_CNT   16U         // > ETH_RX_DESC_CNT: extra headroom for UDP stress bursts
#define ETHIF_TX_TIMEOUT_MS 2000U
#define LINK_POLL_MS        100U

typedef struct
{
    struct pbuf_custom pbuf_custom;
    uint8_t buff[(ETH_RX_BUFFER_SIZE + 31) & ~31] __attribute__((aligned(32)));
} RxBuff_t;

// The DMA's descriptors, in the non-cacheable RAM_ETH (stm32h755_cm7.ld)
static ETH_DMADescTypeDef s_rxDesc[ETH_RX_DESC_CNT] __attribute__((section(".bss.eth_nocache.rx"), aligned(32)));
static ETH_DMADescTypeDef s_txDesc[ETH_TX_DESC_CNT] __attribute__((section(".bss.eth_nocache.tx"), aligned(32)));

// The receive buffers: lwIP's memory pool, its array in RAM_ETH too (the
// linker script places memp_memory_RX_POOL_base, see lwip/arch/cc.h)
LWIP_MEMPOOL_DECLARE(RX_POOL, ETH_RX_BUFFER_CNT, sizeof(RxBuff_t), "Zero-copy RX PBUF pool");

static ETH_HandleTypeDef s_eth;
static ETH_TxPacketConfig s_txConfig;
static volatile int s_rxAllocFailed;
static SemaphoreHandle_t s_rxSem;
static SemaphoreHandle_t s_txSem;
static SemaphoreHandle_t s_ethMutex;    // the receive side vs. the link task's stop/start
static lan8742_Object_t s_phy;
static int s_phyOk;

static void pbuf_free_custom(struct pbuf* p);

// --------------------------------------------------------------------------
// PHY register access (LAN8742 driver)
// --------------------------------------------------------------------------
static int32_t PhyIoInit(void)
{
    HAL_ETH_SetMDIOClockRange(&s_eth);
    return 0;
}
static int32_t PhyIoDeInit(void) { return 0; }
static int32_t PhyIoRead(uint32_t dev, uint32_t reg, uint32_t* val)
{
    return HAL_ETH_ReadPHYRegister(&s_eth, dev, reg, val) == HAL_OK ? 0 : -1;
}
static int32_t PhyIoWrite(uint32_t dev, uint32_t reg, uint32_t val)
{
    return HAL_ETH_WritePHYRegister(&s_eth, dev, reg, val) == HAL_OK ? 0 : -1;
}
static int32_t PhyIoGetTick(void) { return (int32_t)HAL_GetTick(); }

static lan8742_IOCtx_t s_phyIo = { PhyIoInit, PhyIoDeInit, PhyIoWrite, PhyIoRead, PhyIoGetTick };

/// Speed and duplex from the PHY's link state; false if the link is down
static int PhyLinkConfig(int32_t state, uint32_t* speed, uint32_t* duplex)
{
    switch (state) {
    case LAN8742_STATUS_100MBITS_FULLDUPLEX: *speed = ETH_SPEED_100M; *duplex = ETH_FULLDUPLEX_MODE; return 1;
    case LAN8742_STATUS_100MBITS_HALFDUPLEX: *speed = ETH_SPEED_100M; *duplex = ETH_HALFDUPLEX_MODE; return 1;
    case LAN8742_STATUS_10MBITS_FULLDUPLEX:  *speed = ETH_SPEED_10M;  *duplex = ETH_FULLDUPLEX_MODE; return 1;
    case LAN8742_STATUS_10MBITS_HALFDUPLEX:  *speed = ETH_SPEED_10M;  *duplex = ETH_HALFDUPLEX_MODE; return 1;
    default: return 0;
    }
}

/// Apply the negotiated speed and duplex and start the MAC and DMA
static void StartMac(uint32_t speed, uint32_t duplex)
{
    ETH_MACConfigTypeDef mac = {0};
    HAL_ETH_GetMACConfig(&s_eth, &mac);
    mac.DuplexMode = duplex;
    mac.Speed = speed;
    HAL_ETH_SetMACConfig(&s_eth, &mac);
    HAL_ETH_Start_IT(&s_eth);
}

// --------------------------------------------------------------------------
// lwIP -> ETH
// --------------------------------------------------------------------------
static void ReceiveTask(void* arg);

static void low_level_init(struct netif* netif)
{
    // A MAC address from the 96-bit unique ID: locally administered (0x02),
    // the same on every boot of this chip
    const uint32_t uid0 = HAL_GetUIDw0(), uid1 = HAL_GetUIDw1(), uid2 = HAL_GetUIDw2();
    const uint32_t mix = uid0 ^ (uid1 * 31u) ^ (uid2 * 131u);
    netif->hwaddr_len = ETH_HWADDR_LEN;
    netif->hwaddr[0] = 0x02;
    netif->hwaddr[1] = 0x80;
    netif->hwaddr[2] = (uint8_t)(mix >> 24);
    netif->hwaddr[3] = (uint8_t)(mix >> 16);
    netif->hwaddr[4] = (uint8_t)(mix >> 8);
    netif->hwaddr[5] = (uint8_t)mix;

    s_eth.Instance = ETH;
    s_eth.Init.MACAddr = netif->hwaddr;
    s_eth.Init.MediaInterface = HAL_ETH_RMII_MODE;
    s_eth.Init.RxDesc = s_rxDesc;
    s_eth.Init.TxDesc = s_txDesc;
    s_eth.Init.RxBuffLen = ETH_RX_BUFFER_SIZE;
    if (HAL_ETH_Init(&s_eth) != HAL_OK)
        LWIP_PLATFORM_ASSERT("HAL_ETH_Init failed");

    netif->mtu = ETH_MAX_PAYLOAD;
    netif->flags |= NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_IGMP;

    LWIP_MEMPOOL_INIT(RX_POOL);

    memset(&s_txConfig, 0, sizeof s_txConfig);
    s_txConfig.Attributes = ETH_TX_PACKETS_FEATURES_CSUM | ETH_TX_PACKETS_FEATURES_CRCPAD;
    s_txConfig.ChecksumCtrl = ETH_CHECKSUM_IPHDR_PAYLOAD_INSERT_PHDR_CALC;
    s_txConfig.CRCPadCtrl = ETH_CRC_PAD_INSERT;

    s_rxSem = xSemaphoreCreateBinary();
    s_txSem = xSemaphoreCreateBinary();
    s_ethMutex = xSemaphoreCreateMutex();
    configASSERT(s_rxSem && s_txSem && s_ethMutex);
    BaseType_t created = xTaskCreate(ReceiveTask, "EthRx", 512, netif, configMAX_PRIORITIES - 2, NULL);
    configASSERT(created == pdPASS);

    // The interface is always up (administratively): DHCP won't start on one
    // that is down. Only its link follows the cable (the link task), and DHCP
    // follows the link.
    netif_set_up(netif);
    netif_set_link_down(netif);

    LAN8742_RegisterBusIO(&s_phy, &s_phyIo);
    s_phyOk = LAN8742_Init(&s_phy) == LAN8742_STATUS_OK;
    if (!s_phyOk)
        printf("Ethernet: no LAN8742 PHY found\n");
}

static err_t low_level_output(struct netif* netif, struct pbuf* p)
{
    (void)netif;
    ETH_BufferTypeDef txBuffer[ETH_TX_DESC_CNT];
    memset(txBuffer, 0, sizeof txBuffer);

    uint32_t i = 0;
    for (struct pbuf* q = p; q != NULL; q = q->next) {
        if (i >= ETH_TX_DESC_CNT)
            return ERR_IF;
        // The DMA reads RAM, not the data cache: write this part back first
        SCB_CleanDCache_by_Addr((uint32_t*)((uint32_t)q->payload & ~31u),
                                (int32_t)(q->len + ((uint32_t)q->payload & 31u)));
        txBuffer[i].buffer = (uint8_t*)q->payload;
        txBuffer[i].len = q->len;
        if (i > 0)
            txBuffer[i - 1].next = &txBuffer[i];
        i++;
    }

    s_txConfig.Length = p->tot_len;
    s_txConfig.TxBuffer = txBuffer;
    s_txConfig.pData = p;
    pbuf_ref(p);    // released by HAL_ETH_TxFreeCallback() once sent

    // Frames the DMA has sent: their descriptors back, their pbufs freed
    HAL_ETH_ReleaseTxPacket(&s_eth);
    for (;;) {
        if (HAL_ETH_Transmit_IT(&s_eth, &s_txConfig) == HAL_OK)
            return ERR_OK;
        if ((HAL_ETH_GetError(&s_eth) & HAL_ETH_ERROR_BUSY) == 0)
            break;      // stopped (link down) or another error
        // No free descriptor: wait for one to be sent, release it, try again.
        // None within the timeout (the MAC stopped meanwhile): give up rather
        // than hold the tcpip thread, which the link task needs.
        if (xSemaphoreTake(s_txSem, pdMS_TO_TICKS(ETHIF_TX_TIMEOUT_MS)) != pdTRUE) {
            HAL_ETH_ReleaseTxPacket(&s_eth);
            if (HAL_ETH_Transmit_IT(&s_eth, &s_txConfig) == HAL_OK)
                return ERR_OK;
            break;
        }
        HAL_ETH_ReleaseTxPacket(&s_eth);
    }
    pbuf_free(p);   // the reference taken for the DMA
    return ERR_IF;
}

// --------------------------------------------------------------------------
// ETH -> lwIP
// --------------------------------------------------------------------------
/// The next received frame, or NULL. Under s_ethMutex: the link task stops
/// and starts the DMA, which reallocates the receive descriptors.
static struct pbuf* low_level_input(void)
{
    struct pbuf* p = NULL;
    xSemaphoreTake(s_ethMutex, portMAX_DELAY);
    if (!s_rxAllocFailed)
        HAL_ETH_ReadData(&s_eth, (void**)&p);
    xSemaphoreGive(s_ethMutex);
    return p;
}

static void ReceiveTask(void* arg)
{
    struct netif* netif = (struct netif*)arg;
    for (;;) {
        xSemaphoreTake(s_rxSem, portMAX_DELAY);
        struct pbuf* p;
        while ((p = low_level_input()) != NULL) {
            if (netif->input(p, netif) != ERR_OK)
                pbuf_free(p);
        }
    }
}

static void pbuf_free_custom(struct pbuf* p)
{
    // The free and the flag together, against HAL_ETH_RxAllocateCallback()'s
    // allocation and flag: otherwise the last buffer could come back between
    // a failed allocation and its flag, and nothing would wake the receive
    // task again
    SYS_ARCH_DECL_PROTECT(lev);
    SYS_ARCH_PROTECT(lev);
    LWIP_MEMPOOL_FREE(RX_POOL, (struct pbuf_custom*)p);
    const int ranOut = s_rxAllocFailed;
    s_rxAllocFailed = 0;
    SYS_ARCH_UNPROTECT(lev);
    // A buffer is free again: the DMA can have it, if it ran out
    if (ranOut)
        xSemaphoreGive(s_rxSem);
}

err_t ethernetif_init(struct netif* netif)
{
    LWIP_ASSERT("netif != NULL", netif != NULL);
#if LWIP_NETIF_HOSTNAME
    netif->hostname = "pumptron-h755";
#endif
    netif->name[0] = IFNAME0;
    netif->name[1] = IFNAME1;
    netif->output = etharp_output;
    netif->linkoutput = low_level_output;
    low_level_init(netif);
    return ERR_OK;
}

// --------------------------------------------------------------------------
// The cable
// --------------------------------------------------------------------------
static void LinkTask(void* arg)
{
    struct netif* netif = (struct netif*)arg;
    for (;;) {
        uint32_t speed = 0, duplex = 0;
        const int up = s_phyOk && PhyLinkConfig(LAN8742_GetLinkState(&s_phy), &speed, &duplex);
        // The MAC stopped or started, and the link set, with nothing else in
        // the driver: the lwIP core lock keeps out the sends (lwIP sends with
        // it held), s_ethMutex the receive task
        if (netif_is_link_up(netif) && !up) {
            printf("Ethernet: link down\n");
            xSemaphoreTake(s_ethMutex, portMAX_DELAY);
            LOCK_TCPIP_CORE();
            netif_set_link_down(netif);
            HAL_ETH_Stop_IT(&s_eth);
            UNLOCK_TCPIP_CORE();
            xSemaphoreGive(s_ethMutex);
        } else if (!netif_is_link_up(netif) && up) {
            printf("Ethernet: link up, %s Mbit/s, %s duplex\n",
                   speed == ETH_SPEED_100M ? "100" : "10",
                   duplex == ETH_FULLDUPLEX_MODE ? "full" : "half");
            xSemaphoreTake(s_ethMutex, portMAX_DELAY);
            LOCK_TCPIP_CORE();
            StartMac(speed, duplex);
            netif_set_link_up(netif);
            UNLOCK_TCPIP_CORE();
            xSemaphoreGive(s_ethMutex);
        }
        vTaskDelay(pdMS_TO_TICKS(LINK_POLL_MS));
    }
}

void ethernetif_start_link_task(struct netif* netif)
{
    BaseType_t created = xTaskCreate(LinkTask, "EthLink", 512, netif, tskIDLE_PRIORITY + 2, NULL);
    configASSERT(created == pdPASS);
}

// --------------------------------------------------------------------------
// HAL ETH callbacks and MSP
// --------------------------------------------------------------------------
void HAL_ETH_RxAllocateCallback(uint8_t** buff)
{
    SYS_ARCH_DECL_PROTECT(lev);
    SYS_ARCH_PROTECT(lev);
    struct pbuf_custom* p = LWIP_MEMPOOL_ALLOC(RX_POOL);
    if (!p)
        s_rxAllocFailed = 1;    // with the allocation: see pbuf_free_custom()
    SYS_ARCH_UNPROTECT(lev);
    if (p) {
        *buff = (uint8_t*)p + offsetof(RxBuff_t, buff);
        p->custom_free_function = pbuf_free_custom;
        // Every time: lwIP or the application may have changed the pbuf
        pbuf_alloced_custom(PBUF_RAW, 0, PBUF_REF, p, *buff, ETH_RX_BUFFER_SIZE);
    } else {
        *buff = NULL;
    }
}

void HAL_ETH_RxLinkCallback(void** pStart, void** pEnd, uint8_t* buff, uint16_t length)
{
    struct pbuf** ppStart = (struct pbuf**)pStart;
    struct pbuf** ppEnd = (struct pbuf**)pEnd;
    struct pbuf* p = (struct pbuf*)(buff - offsetof(RxBuff_t, buff));
    p->next = NULL;
    p->tot_len = 0;
    p->len = length;
    if (!*ppStart)
        *ppStart = p;
    else
        (*ppEnd)->next = p;
    *ppEnd = p;
    for (p = *ppStart; p != NULL; p = p->next)
        p->tot_len += length;
    // The buffer is in non-cacheable RAM_ETH: nothing to invalidate
}

void HAL_ETH_TxFreeCallback(uint32_t* buff)
{
    pbuf_free((struct pbuf*)buff);
}

void HAL_ETH_RxCpltCallback(ETH_HandleTypeDef* heth)
{
    (void)heth;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_rxSem, &woken);
    portYIELD_FROM_ISR(woken);
}

void HAL_ETH_TxCpltCallback(ETH_HandleTypeDef* heth)
{
    (void)heth;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_txSem, &woken);
    portYIELD_FROM_ISR(woken);
}

void HAL_ETH_ErrorCallback(ETH_HandleTypeDef* heth)
{
    BaseType_t woken = pdFALSE;
    if ((HAL_ETH_GetDMAError(heth) & ETH_DMACSR_RBU) == ETH_DMACSR_RBU)
        xSemaphoreGiveFromISR(s_rxSem, &woken);
    if ((HAL_ETH_GetDMAError(heth) & ETH_DMACSR_TBU) == ETH_DMACSR_TBU)
        xSemaphoreGiveFromISR(s_txSem, &woken);
    portYIELD_FROM_ISR(woken);
}

void ETH_IRQHandler(void)
{
    HAL_ETH_IRQHandler(&s_eth);
}

void HAL_ETH_MspInit(ETH_HandleTypeDef* heth)
{
    (void)heth;
    // The RMII pins are set up in system.c, before the M4 runs: they share
    // ports with the M4's LEDs and button

    // 7: below configMAX_SYSCALL_INTERRUPT_PRIORITY (5), so the callbacks may
    // give semaphores
    HAL_NVIC_SetPriority(ETH_IRQn, 7, 0);
    HAL_NVIC_EnableIRQ(ETH_IRQn);

    __HAL_RCC_ETH1MAC_CLK_ENABLE();
    __HAL_RCC_ETH1TX_CLK_ENABLE();
    __HAL_RCC_ETH1RX_CLK_ENABLE();
}
