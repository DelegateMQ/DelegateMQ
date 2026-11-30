/// @file HsemSignal.h
/// NUCLEO-H755ZI-Q: ShmRingTransport's doorbell between the cores (IShmSignal),
/// from the STM32H7's hardware semaphores. Built into both images.
///
/// NotifyPeer() takes and releases the peer's doorbell semaphore. The release
/// interrupts the peer, which enabled notifications for it (HSEM1_IRQn on the
/// M7, HSEM2_IRQn on the M4); the interrupt gives a FreeRTOS binary semaphore,
/// and WaitForData() takes it. A binary semaphore latches, so a release that
/// comes before the receive task waits isn't missed.
///
/// Only this core takes its peer's doorbell, and Send() calls NotifyPeer()
/// under its own lock, so the take never finds the semaphore busy.

#ifndef H755_HSEM_SIGNAL_H
#define H755_HSEM_SIGNAL_H

#include "port/transport/shm-ring/ShmRingTransport.h"
#include "FreeRTOS.h"
#include "semphr.h"
#include <chrono>
#include <cstdint>

class HsemSignal : public dmq::transport::IShmSignal
{
public:
    /// @param listenId HSEM whose release means "data for this core"
    /// @param peerId   HSEM whose release means "data for the peer"
    HsemSignal(uint32_t listenId, uint32_t peerId);

    /// Enable this core's HSEM interrupt and the notification for listenId.
    /// Once, before the transport is created; interrupts may come from then on.
    void Start();

    /// Turn the notification and this core's HSEM interrupt off again, once
    /// the transport is closed
    void Stop();

    void NotifyPeer() override;
    bool WaitForData(std::chrono::milliseconds timeout) override;

    /// Doorbells received (interrupts that gave the semaphore)
    uint32_t GetWakeCount() const { return m_wakes; }

    /// From this core's HSEM interrupt (HAL_HSEM_FreeCallback in HsemSignal.cpp)
    void OnFreeFromIsr(uint32_t semMask);

private:
    const uint32_t m_listenId;
    const uint32_t m_peerId;
    StaticSemaphore_t m_semBuffer;
    SemaphoreHandle_t m_sem = nullptr;
    volatile uint32_t m_wakes = 0;
};

#endif // H755_HSEM_SIGNAL_H
