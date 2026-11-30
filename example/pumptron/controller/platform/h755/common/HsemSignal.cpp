/// @file HsemSignal.cpp
/// NUCLEO-H755ZI-Q: the HSEM doorbell (HsemSignal.h) and this core's HSEM
/// interrupt handler. Built into both images; CORE_CM7 / CORE_CM4 (set by
/// CMakeLists.txt) pick the core's interrupt.

#include "HsemSignal.h"
#include "stm32h7xx_hal.h"

#if defined(CORE_CM7)
#define HSEM_CORE_IRQn HSEM1_IRQn
#define HSEM_CORE_IRQHandler HSEM1_IRQHandler
#else
#define HSEM_CORE_IRQn HSEM2_IRQn
#define HSEM_CORE_IRQHandler HSEM2_IRQHandler
#endif

// The one doorbell on this core (a second one would need a list)
static HsemSignal* s_signal = nullptr;

HsemSignal::HsemSignal(uint32_t listenId, uint32_t peerId)
    : m_listenId(listenId), m_peerId(peerId)
{
}

void HsemSignal::Start()
{
    if (!m_sem)
        m_sem = xSemaphoreCreateBinaryStatic(&m_semBuffer);
    s_signal = this;
    __HAL_RCC_HSEM_CLK_ENABLE();
    // No release from before this core listened
    __HAL_HSEM_CLEAR_FLAG(__HAL_HSEM_SEMID_TO_MASK(m_listenId));
    // 6: below configMAX_SYSCALL_INTERRUPT_PRIORITY (5), so the handler may
    // give the semaphore
    NVIC_SetPriority(HSEM_CORE_IRQn, 6);
    NVIC_EnableIRQ(HSEM_CORE_IRQn);
    HAL_HSEM_ActivateNotification(__HAL_HSEM_SEMID_TO_MASK(m_listenId));
}

void HsemSignal::Stop()
{
    const uint32_t mask = __HAL_HSEM_SEMID_TO_MASK(m_listenId);
    HAL_HSEM_DeactivateNotification(mask);
    NVIC_DisableIRQ(HSEM_CORE_IRQn);
    __HAL_HSEM_CLEAR_FLAG(mask);
    NVIC_ClearPendingIRQ(HSEM_CORE_IRQn);
    s_signal = nullptr;
}

void HsemSignal::NotifyPeer()
{
    // The release is what interrupts the peer; take it first, as the HSEM
    // only signals a release of a semaphore that was taken
    if (HAL_HSEM_FastTake(m_peerId) == HAL_OK)
        HAL_HSEM_Release(m_peerId, 0);
}

bool HsemSignal::WaitForData(std::chrono::milliseconds timeout)
{
    const auto ms = timeout.count();
    const TickType_t ticks = ms <= 0 ? 0 : pdMS_TO_TICKS(static_cast<uint32_t>(ms));
    return xSemaphoreTake(m_sem, ticks) == pdTRUE;
}

void HsemSignal::OnFreeFromIsr(uint32_t semMask)
{
    const uint32_t mask = __HAL_HSEM_SEMID_TO_MASK(m_listenId);
    if ((semMask & mask) == 0)
        return;
    // HAL_HSEM_IRQHandler() turned the notification off: on again for the next one
    HAL_HSEM_ActivateNotification(mask);
    __DSB();    // the HSEM writes done before the interrupt returns
    m_wakes = m_wakes + 1;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(m_sem, &woken);
    portYIELD_FROM_ISR(woken);
}

extern "C" void HAL_HSEM_FreeCallback(uint32_t SemMask)
{
    if (s_signal)
        s_signal->OnFreeFromIsr(SemMask);
}

extern "C" void HSEM_CORE_IRQHandler(void)
{
    HAL_HSEM_IRQHandler();
}
