/// @file firmware/main.cpp
/// @brief STM32F4 Discovery (STM32F407VG, 168 MHz) FreeRTOS + USART6
///        + 1 kHz HW Timer ISR + Static-Pool Zero-Heap DelegateMQ Stress Test.
///
/// Pipeline:
///   Host (SerialTransport, COM3 115200 8N1)
///     <==> USART6 IRQ (PC6 TX, PC7 RX) -> Stm32UartTransport (FramedStreamTransport)
///            -> UartRxTask -> DataBus ("f4/ping")
///            -> WorkerA / WorkerB (even/odd seq, FullPolicy::TIMEOUT)
///            -> verify Ping CRC, XOR payload ^ 0xA5, recompute CRC, stamp F4 stats
///            -> DataBus ("f4/pong") -> NetTxThread -> Stm32UartTransport -> Host
///          + TIM6 1 kHz HW Timer IRQ -> IsrDelegate + SpscRing<uint32_t, 64>
///            -> IsrDrainTask -> IsrWorker
///
/// Memory model:
///   - DMQ_XALLOCATOR_STATIC_POOLS: all DelegateMQ runtime objects come from
///     static .bss pools (0 dynamic allocations after startup).
///   - All task stacks and queue storage are statically allocated in main SRAM.
///   - FreeRTOS heap (64 KB) lives in CCM RAM; operator new and wrapped
///     malloc/calloc/realloc count any post-init allocations (must stay 0).

#include "stm32f4xx_hal.h"
#include "stm32f4_discovery.h"
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include "semphr.h"

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/util/LogSinks.h"
#include "delegate-mq/extras/util/SpscRing.h"
#include "StressProtocol.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <new>
#include <reent.h>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace dmq::transport;
using namespace dmq::databus;
using namespace dmq::serialization::serializer;
using namespace stm32f4stress;

// ---------------------------------------------------------------------------
// Globals required by Stm32UartTransport / STM32 HAL
// ---------------------------------------------------------------------------
dmq::transport::Stm32UartTransport* g_uartTransportInstance = nullptr;

extern "C" {
UART_HandleTypeDef huart6;
#if defined(STRESS_UART_DMA)
// USART6 by DMA: DMA2 channel 5, stream 1 RX (circular), stream 6 TX
DMA_HandleTypeDef hdma_usart6_rx;
DMA_HandleTypeDef hdma_usart6_tx;
// Holds the bytes between two receive events (half of it per interrupt at most)
alignas(32) static uint8_t s_uartDmaRx[256];
#endif
TIM_HandleTypeDef  htim6;
__attribute__((section(".ccmram"), aligned(8))) uint8_t ucHeap[configTOTAL_HEAP_SIZE];
DMQ_NORETURN void StressFaultHalt(const char* reason);
}

// ---------------------------------------------------------------------------
// Post-init heap allocation tracker (must remain 0 during active stress!)
// ---------------------------------------------------------------------------
static std::atomic<uint32_t> s_runtimeAllocArmed{ 0 };
static std::atomic<uint32_t> s_postInitAllocs{ 0 };

static inline void TrackPostInitAlloc() noexcept
{
    if (s_runtimeAllocArmed.load(std::memory_order_relaxed) != 0u) {
        s_postInitAllocs.fetch_add(1u, std::memory_order_relaxed);
    }
}

void* operator new(size_t n)
{
    TrackPostInitAlloc();
    void* p = pvPortMalloc(n);
    configASSERT(p);
    return p;
}
void* operator new[](size_t n)
{
    TrackPostInitAlloc();
    void* p = pvPortMalloc(n);
    configASSERT(p);
    return p;
}
void* operator new(size_t n, const std::nothrow_t&) noexcept
{
    TrackPostInitAlloc();
    return pvPortMalloc(n);
}
void* operator new[](size_t n, const std::nothrow_t&) noexcept
{
    TrackPostInitAlloc();
    return pvPortMalloc(n);
}
void operator delete(void* p) noexcept             { vPortFree(p); }
void operator delete[](void* p) noexcept           { vPortFree(p); }
void operator delete(void* p, size_t) noexcept     { vPortFree(p); }
void operator delete[](void* p, size_t) noexcept   { vPortFree(p); }

extern "C" {
void* __real_malloc(size_t n);
void* __real_calloc(size_t nmemb, size_t size);
void* __real_realloc(void* ptr, size_t size);
void* __real__malloc_r(struct _reent* r, size_t n);
void* __real__calloc_r(struct _reent* r, size_t nmemb, size_t size);
void* __real__realloc_r(struct _reent* r, void* ptr, size_t size);

void* __wrap_malloc(size_t n)
{
    TrackPostInitAlloc();
    return __real_malloc(n);
}
void* __wrap_calloc(size_t nmemb, size_t size)
{
    TrackPostInitAlloc();
    return __real_calloc(nmemb, size);
}
void* __wrap_realloc(void* ptr, size_t size)
{
    TrackPostInitAlloc();
    return __real_realloc(ptr, size);
}
void* __wrap__malloc_r(struct _reent* r, size_t n)
{
    TrackPostInitAlloc();
    return __real__malloc_r(r, n);
}
void* __wrap__calloc_r(struct _reent* r, size_t nmemb, size_t size)
{
    TrackPostInitAlloc();
    return __real__calloc_r(r, nmemb, size);
}
void* __wrap__realloc_r(struct _reent* r, void* ptr, size_t size)
{
    TrackPostInitAlloc();
    return __real__realloc_r(r, ptr, size);
}
} // extern "C"

namespace {

// ---------------------------------------------------------------------------
// Priorities & static stacks (words)
// ---------------------------------------------------------------------------
constexpr int      PRIORITY_WORK        = 3;
constexpr int      PRIORITY_LINK        = 4;
constexpr int      PRIORITY_ISR_WORKER  = 5;  // above data workers, below timer daemon (6)

constexpr uint32_t STARTUP_STACK_WORDS  = 1024;
constexpr uint32_t UART_RX_STACK_WORDS  = 1024;
constexpr uint32_t ISR_DRAIN_STACK_WORDS = 512;
constexpr uint32_t NET_TX_STACK_WORDS   = 1024;
constexpr uint32_t WORKER_STACK_WORDS   = 1024;
constexpr uint32_t ISR_WORK_STACK_WORDS = 768;

constexpr size_t   THREAD_QUEUE_DEPTH   = 16;
constexpr auto     WATCHDOG_TIMEOUT     = std::chrono::seconds(10);

StackType_t  s_startupStack[STARTUP_STACK_WORDS];
StaticTask_t s_startupTcb;

StackType_t  s_uartRxStack[UART_RX_STACK_WORDS];
StaticTask_t s_uartRxTcb;
TaskHandle_t s_uartRxHandle = nullptr;

StackType_t  s_isrDrainStack[ISR_DRAIN_STACK_WORDS];
StaticTask_t s_isrDrainTcb;
TaskHandle_t s_isrDrainHandle = nullptr;

StackType_t  s_netTxStack[NET_TX_STACK_WORDS];
StackType_t  s_workerAStack[WORKER_STACK_WORDS];
StackType_t  s_workerBStack[WORKER_STACK_WORDS];
StackType_t  s_isrWorkerStack[ISR_WORK_STACK_WORDS];

alignas(8) uint8_t s_netTxQueueMem[Thread::QueueMemSize(THREAD_QUEUE_DEPTH)];
alignas(8) uint8_t s_workerAQueueMem[Thread::QueueMemSize(THREAD_QUEUE_DEPTH)];
alignas(8) uint8_t s_workerBQueueMem[Thread::QueueMemSize(THREAD_QUEUE_DEPTH)];
alignas(8) uint8_t s_isrWorkerQueueMem[Thread::QueueMemSize(THREAD_QUEUE_DEPTH)];

StaticSemaphore_t s_isrDrainSemBuf;
SemaphoreHandle_t s_isrDrainSem = nullptr;

// ---------------------------------------------------------------------------
// DelegateMQ / transport globals
// ---------------------------------------------------------------------------
Stm32UartTransport s_uart;
Participant*       s_uartPart = nullptr;

Thread* s_netTxThread    = nullptr;
Thread* s_workerAThread  = nullptr;
Thread* s_workerBThread  = nullptr;
Thread* s_isrWorkerThread = nullptr;

IsrDelegate<void(uint32_t, bool)>* s_isrDelegate = nullptr;
SpscRing<uint32_t, 64>             s_isrRing;

// ---------------------------------------------------------------------------
// Session & health telemetry (32-bit atomics only on Cortex-M4)
// ---------------------------------------------------------------------------
std::atomic<uint32_t> s_activeSession{ 0 };
std::atomic<uint32_t> s_isrActive{ 0 };
std::atomic<uint32_t> s_isrSeqGen{ 0 };

std::atomic<uint32_t> s_rxCount{ 0 };
std::atomic<uint32_t> s_txCount{ 0 };
std::atomic<uint32_t> s_workerACount{ 0 };
std::atomic<uint32_t> s_workerBCount{ 0 };
std::atomic<uint32_t> s_isrCount{ 0 };
std::atomic<uint32_t> s_ringCount{ 0 };
std::atomic<uint32_t> s_isrOrderErr{ 0 };
std::atomic<uint32_t> s_isrContextErr{ 0 };
std::atomic<uint32_t> s_crcErr{ 0 };
std::atomic<uint32_t> s_queueDrop{ 0 };
std::atomic<uint32_t> s_recentBp{ 0 };

// Baseline transport / ISR drop counters captured at CMD_START
uint32_t s_uartRecvErrBase     = 0;
uint32_t s_uartSendErrBase     = 0;
uint32_t s_uartOverflowBase    = 0;
uint32_t s_uartLineErrBase     = 0;
uint32_t s_isrRingDropBase     = 0;
uint32_t s_isrDelegateDropBase = 0;

// Owned exclusively by IsrWorker thread (single consumer of s_isrRing)
uint32_t s_lastIsrSeq  = 0;
uint32_t s_lastRingSeq = 0;

/// Runs exclusively on IsrWorker (the sole consumer of s_isrRing) so single-
/// consumer ordering holds even across back-to-back sessions without reset.
void ResetIsrConsumerState()
{
    uint32_t dummy = 0;
    while (s_isrRing.Pop(dummy)) {}
    s_lastIsrSeq  = 0;
    s_lastRingSeq = 0;
}

void ResetSessionStats(uint32_t sessionId)
{
    // Stop TIM6 ISR posts and let any in-flight ISR/drain work enqueue onto IsrWorker
    s_isrActive.store(0u, std::memory_order_release);
    vTaskDelay(pdMS_TO_TICKS(5));

    // Synchronously drain s_isrRing and reset consumer state on IsrWorker itself
    if (s_isrWorkerThread) {
        auto resetDel = MakeDelegate(&ResetIsrConsumerState, *s_isrWorkerThread,
                                     std::chrono::milliseconds(500));
        resetDel();
    }

    s_activeSession.store(sessionId, std::memory_order_relaxed);
    s_isrSeqGen.store(0u, std::memory_order_relaxed);
    s_rxCount.store(0u, std::memory_order_relaxed);
    s_txCount.store(0u, std::memory_order_relaxed);
    s_workerACount.store(0u, std::memory_order_relaxed);
    s_workerBCount.store(0u, std::memory_order_relaxed);
    s_isrCount.store(0u, std::memory_order_relaxed);
    s_ringCount.store(0u, std::memory_order_relaxed);
    s_isrOrderErr.store(0u, std::memory_order_relaxed);
    s_isrContextErr.store(0u, std::memory_order_relaxed);
    s_crcErr.store(0u, std::memory_order_relaxed);
    s_queueDrop.store(0u, std::memory_order_relaxed);
    s_recentBp.store(0u, std::memory_order_relaxed);

    s_uartRecvErrBase     = s_uart.GetRecvErrorCount();
    s_uartSendErrBase     = s_uart.GetSendErrorCount();
    s_uartOverflowBase    = s_uart.GetRxOverflowCount();
    s_uartLineErrBase     = s_uart.GetUartErrorCount();
    s_isrRingDropBase     = s_isrRing.GetDroppedCount();
    s_isrDelegateDropBase = s_isrDelegate ? static_cast<uint32_t>(s_isrDelegate->GetDroppedCount()) : 0u;

    // Reset post-init heap counter for this session
    s_postInitAllocs.store(0u, std::memory_order_relaxed);
}

void OnQueueDropped(size_t)
{
    s_queueDrop.fetch_add(1u, std::memory_order_relaxed);
    s_recentBp.store(1u, std::memory_order_relaxed);
}

void OnUartStreamError(StreamError)
{
    s_recentBp.store(1u, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// 1 kHz Hardware Timer ISR (TIM6) -> IsrDelegate + SpscRing
// ---------------------------------------------------------------------------
void WakeIsrDrainFromIsr()
{
    BaseType_t woken = pdFALSE;
    if (s_isrDrainSem) {
        xSemaphoreGiveFromISR(s_isrDrainSem, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

void OnIsrWork(uint32_t seq, bool inIsr)
{
    if (!inIsr)
        s_isrContextErr.fetch_add(1u, std::memory_order_relaxed);

    if (s_lastIsrSeq != 0u && seq != s_lastIsrSeq + 1u)
        s_isrOrderErr.fetch_add(1u, std::memory_order_relaxed);
    s_lastIsrSeq = seq;
    s_isrCount.fetch_add(1u, std::memory_order_relaxed);

    uint32_t ringVal = 0;
    while (s_isrRing.Pop(ringVal)) {
        if (s_lastRingSeq != 0u && ringVal != s_lastRingSeq + 1u)
            s_isrOrderErr.fetch_add(1u, std::memory_order_relaxed);
        s_lastRingSeq = ringVal;
        s_ringCount.fetch_add(1u, std::memory_order_relaxed);
    }
}

void IsrDrainTask(void*)
{
    for (;;) {
        if (xSemaphoreTake(s_isrDrainSem, pdMS_TO_TICKS(50)) == pdTRUE)
            IsrDelegates::ProcessAll();
    }
}

// ---------------------------------------------------------------------------
// DataBus packet & control handlers (free functions: zero lambda heap allocs)
// ---------------------------------------------------------------------------
void ProcessWorkerPacket(const StressPacket& inPkt, std::atomic<uint32_t>& workerCounter)
{
    workerCounter.fetch_add(1u, std::memory_order_relaxed);

    StressPacket pkt = inPkt;
    const uint32_t rx = s_rxCount.fetch_add(1u, std::memory_order_relaxed) + 1u;

    if (!pkt.TransformToPong())
        s_crcErr.fetch_add(1u, std::memory_order_relaxed);

    if (s_recentBp.exchange(0u, std::memory_order_relaxed) != 0u)
        pkt.flags |= FLAG_F4_BACKPRESSURE;

    pkt.rxCount        = rx;
    pkt.isrCount       = s_isrCount.load(std::memory_order_relaxed);
    pkt.postInitAllocs = s_postInitAllocs.load(std::memory_order_relaxed);

    s_txCount.fetch_add(1u, std::memory_order_relaxed);
    BSP_LED_Toggle(LED6);
    DataBus::Publish<StressPacket>(TOPIC_PONG, pkt);
}

void OnWorkerAPacket(const StressPacket& pkt) { ProcessWorkerPacket(pkt, s_workerACount); }
void OnWorkerBPacket(const StressPacket& pkt) { ProcessWorkerPacket(pkt, s_workerBCount); }

void OnPingFromHost(const StressPacket& pkt)
{
    if (pkt.sessionId != s_activeSession.load(std::memory_order_relaxed))
        return;

    // Alternate across WorkerA and WorkerB to stress multi-thread DataBus & allocator contention
    if ((pkt.seq & 1u) == 0u)
        DataBus::Publish<StressPacket>(TOPIC_WORK_A, pkt);
    else
        DataBus::Publish<StressPacket>(TOPIC_WORK_B, pkt);
}

uint32_t ComputeMinStackFreeWords()
{
    uint32_t minWords = 0xFFFFFFFFu;
    auto checkTask = [&](TaskHandle_t h) {
        if (h) {
            const uint32_t w = static_cast<uint32_t>(uxTaskGetStackHighWaterMark(h));
            if (w < minWords) minWords = w;
        }
    };
    auto checkDmqThread = [&](Thread* t) {
        if (t) {
            const uint32_t bytes = t->GetStackFreeMin();
            if (bytes != dmq::STACK_UNKNOWN) {
                const uint32_t w = bytes / sizeof(StackType_t);
                if (w < minWords) minWords = w;
            }
        }
    };

    checkTask(s_uartRxHandle);
    checkTask(s_isrDrainHandle);
    checkDmqThread(s_netTxThread);
    checkDmqThread(s_workerAThread);
    checkDmqThread(s_workerBThread);
    checkDmqThread(s_isrWorkerThread);
    return (minWords == 0xFFFFFFFFu) ? 0u : minWords;
}

void PopulatePoolStats(StressControlAck& ack)
{
    XallocPoolStats stats[dmq::XALLOC_MAX_POOLS] = {};
    const size_t n = xalloc_get_pool_stats(stats, dmq::XALLOC_MAX_POOLS);
    uint32_t totalPeakBytes = 0;
    uint32_t worstNum = 0;
    uint32_t worstDen = 1;
    uint32_t worstUsed = 0;
    uint32_t worstCap = 0;
    uint32_t worstBlk = 0;

    for (size_t i = 0; i < n; ++i) {
        totalPeakBytes += stats[i].peakBlocks * stats[i].blockSize;
        if (stats[i].capacity > 0u) {
            // Compare peakBlocks/capacity against worstNum/worstDen via cross-multiply
            if (stats[i].peakBlocks * worstDen > worstNum * stats[i].capacity) {
                worstNum  = stats[i].peakBlocks;
                worstDen  = stats[i].capacity;
                worstUsed = stats[i].peakBlocks;
                worstCap  = stats[i].capacity;
                worstBlk  = stats[i].blockSize;
            }
        }
    }

    ack.poolPeakBytes    = totalPeakBytes;
    ack.maxPoolUsed      = worstUsed;
    ack.maxPoolCap       = worstCap;
    ack.maxPoolBlockSize = worstBlk;
}

void OnControlFromHost(const StressControl& ctrl)
{
    if (ctrl.command == CMD_START) {
        if (s_activeSession.load(std::memory_order_relaxed) != ctrl.sessionId) {
            ResetSessionStats(ctrl.sessionId);
            s_isrActive.store(1u, std::memory_order_release);
        }
    } else if (ctrl.command == CMD_STOP) {
        s_isrActive.store(0u, std::memory_order_release);
        // Brief yield so in-flight ISR/worker work finishes before snapshot
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    StressControlAck ack;
    ack.sessionId         = ctrl.sessionId;
    ack.command           = ctrl.command;
    ack.rxCount           = s_rxCount.load(std::memory_order_relaxed);
    ack.txCount           = s_txCount.load(std::memory_order_relaxed);
    ack.workerACount      = s_workerACount.load(std::memory_order_relaxed);
    ack.workerBCount      = s_workerBCount.load(std::memory_order_relaxed);
    ack.isrCount          = s_isrCount.load(std::memory_order_relaxed);
    ack.ringCount         = s_ringCount.load(std::memory_order_relaxed);
    ack.isrOrderErr       = s_isrOrderErr.load(std::memory_order_relaxed);
    ack.isrContextErr     = s_isrContextErr.load(std::memory_order_relaxed);
    const uint32_t isrDelDrops = s_isrDelegate
        ? (static_cast<uint32_t>(s_isrDelegate->GetDroppedCount()) - s_isrDelegateDropBase)
        : 0u;
    ack.isrDropped        = (s_isrRing.GetDroppedCount() - s_isrRingDropBase) + isrDelDrops;
    ack.crcErr            = s_crcErr.load(std::memory_order_relaxed);
    ack.uartRecvErr       = s_uart.GetRecvErrorCount() - s_uartRecvErrBase;
    ack.uartSendErr       = s_uart.GetSendErrorCount() - s_uartSendErrBase;
    ack.uartRxOverflow    = s_uart.GetRxOverflowCount() - s_uartOverflowBase;
    ack.uartLineErr       = s_uart.GetUartErrorCount() - s_uartLineErrBase;
    ack.queueDrop         = s_queueDrop.load(std::memory_order_relaxed);
    ack.postInitAllocs    = s_postInitAllocs.load(std::memory_order_relaxed);
    ack.freeHeapBytes     = static_cast<uint32_t>(xPortGetFreeHeapSize());
    ack.minFreeHeapBytes  = static_cast<uint32_t>(xPortGetMinimumEverFreeHeapSize());
    ack.minFreeStackWords = ComputeMinStackFreeWords();
    ack.uptimeMs          = static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS);
    PopulatePoolStats(ack);

    DataBus::Publish<StressControlAck>(TOPIC_CONTROL_ACK, ack);
}

void UartRxTask(void*)
{
    for (;;) {
        if (s_uartPart)
            s_uartPart->ProcessIncoming();
        else
            vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void SysTimerCallback(TimerHandle_t)
{
    dmq::util::Timer::ProcessTimers();
}

void StartupTask(void*)
{
    // 1. Deterministically initialize all DelegateMQ singletons, static pools, and locks
    dmq::Init();
    dmq::log::InitStdioSink();
    dmq::SetLogHandler(&dmq::log::StdioSink);

    // 2. Open interrupt-driven USART6 transport (disable auto-ACKs: Pong verifies end-to-end)
#if defined(STRESS_UART_DMA)
    if (s_uart.CreateDma(&huart6, s_uartDmaRx, sizeof(s_uartDmaRx)) != 0)
        StressFaultHalt("USART6 CreateDma failed");
#else
    if (s_uart.Create(&huart6) != 0)
        StressFaultHalt("USART6 Create failed");
#endif
    s_uart.SetSendTransport(nullptr);
    s_uart.SetRecvTimeout(std::chrono::milliseconds(DMQ_UART_RECV_TIMEOUT_MS));
    s_uart.SetRecvErrorHandler(MakeDelegate(&OnUartStreamError));

    // 3. Create 4 static-stack, static-queue DelegateMQ worker threads
    static Thread netTxThread("NetTx", THREAD_QUEUE_DEPTH, FullPolicy::TIMEOUT, std::chrono::milliseconds(500));
    static Thread workerAThread("WorkerA", THREAD_QUEUE_DEPTH, FullPolicy::TIMEOUT, std::chrono::milliseconds(500));
    static Thread workerBThread("WorkerB", THREAD_QUEUE_DEPTH, FullPolicy::TIMEOUT, std::chrono::milliseconds(500));
    static Thread isrWorkerThread("IsrWorker", THREAD_QUEUE_DEPTH, FullPolicy::TIMEOUT, std::chrono::milliseconds(500));

    netTxThread.SetStackMem(s_netTxStack, NET_TX_STACK_WORDS);
    netTxThread.SetQueueMem(s_netTxQueueMem, sizeof(s_netTxQueueMem));
    netTxThread.SetThreadPriority(PRIORITY_LINK);
    netTxThread.SetDroppedHandler(MakeDelegate(&OnQueueDropped));

    workerAThread.SetStackMem(s_workerAStack, WORKER_STACK_WORDS);
    workerAThread.SetQueueMem(s_workerAQueueMem, sizeof(s_workerAQueueMem));
    workerAThread.SetThreadPriority(PRIORITY_WORK);
    workerAThread.SetDroppedHandler(MakeDelegate(&OnQueueDropped));

    workerBThread.SetStackMem(s_workerBStack, WORKER_STACK_WORDS);
    workerBThread.SetQueueMem(s_workerBQueueMem, sizeof(s_workerBQueueMem));
    workerBThread.SetThreadPriority(PRIORITY_WORK);
    workerBThread.SetDroppedHandler(MakeDelegate(&OnQueueDropped));

    isrWorkerThread.SetStackMem(s_isrWorkerStack, ISR_WORK_STACK_WORDS);
    isrWorkerThread.SetQueueMem(s_isrWorkerQueueMem, sizeof(s_isrWorkerQueueMem));
    isrWorkerThread.SetThreadPriority(PRIORITY_ISR_WORKER);
    isrWorkerThread.SetDroppedHandler(MakeDelegate(&OnQueueDropped));

    DMQ_ASSERT_TRUE(netTxThread.CreateThread(WATCHDOG_TIMEOUT));
    DMQ_ASSERT_TRUE(workerAThread.CreateThread(WATCHDOG_TIMEOUT));
    DMQ_ASSERT_TRUE(workerBThread.CreateThread(WATCHDOG_TIMEOUT));
    DMQ_ASSERT_TRUE(isrWorkerThread.CreateThread(WATCHDOG_TIMEOUT));

    s_netTxThread     = &netTxThread;
    s_workerAThread   = &workerAThread;
    s_workerBThread   = &workerBThread;
    s_isrWorkerThread = &isrWorkerThread;

    // 4. Wire DataBus serializers, participant, and subscriptions
    static Serializer<void(StressControl)>    serCtrl;
    static Serializer<void(StressControlAck)> serCtrlAck;
    static Serializer<void(StressPacket)>     serPacket;

    static Participant uartPart(s_uart);
    uartPart.SetSendThread(&netTxThread);
    uartPart.SetSeqHistoryExpiry(std::chrono::milliseconds(200));
    uartPart.AddRemoteTopic(TOPIC_CONTROL_ACK, RID_CONTROL_ACK);
    uartPart.AddRemoteTopic(TOPIC_PONG,        RID_PONG);
    s_uartPart = &uartPart;

    DataBus::AddParticipant(std::shared_ptr<Participant>(&uartPart, [](Participant*) {}));
    DataBus::RegisterSerializer<StressControlAck>(TOPIC_CONTROL_ACK, serCtrlAck);
    DataBus::RegisterSerializer<StressPacket>(TOPIC_PONG,            serPacket);

    DataBus::AddIncomingTopic<StressControl>(TOPIC_CONTROL, RID_CONTROL, uartPart, serCtrl);
    DataBus::AddIncomingTopic<StressPacket>(TOPIC_PING,     RID_PING,    uartPart, serPacket);

    static ScopedConnection cCtrl  = DataBus::Subscribe<StressControl>(TOPIC_CONTROL, MakeDelegate(&OnControlFromHost));
    static ScopedConnection cPing  = DataBus::Subscribe<StressPacket>(TOPIC_PING,     MakeDelegate(&OnPingFromHost));
    static ScopedConnection cWorkA = DataBus::Subscribe<StressPacket>(TOPIC_WORK_A,   MakeDelegate(&OnWorkerAPacket), &workerAThread);
    static ScopedConnection cWorkB = DataBus::Subscribe<StressPacket>(TOPIC_WORK_B,   MakeDelegate(&OnWorkerBPacket), &workerBThread);
    (void)cCtrl; (void)cPing; (void)cWorkA; (void)cWorkB;

    // 5. Wire 1 kHz TIM6 hardware timer ISR -> IsrDelegate + SpscRing -> IsrDrainTask -> IsrWorker
    static IsrDelegate<void(uint32_t, bool)> isrDel(MakeDelegate(&OnIsrWork, isrWorkerThread));
    s_isrDelegate = &isrDel;
    s_isrDrainSem = xSemaphoreCreateBinaryStatic(&s_isrDrainSemBuf);
    DMQ_ASSERT_TRUE(s_isrDrainSem != nullptr);
    IsrDelegates::SetPostHandler(&WakeIsrDrainFromIsr);

    s_isrDrainHandle = xTaskCreateStatic(IsrDrainTask, "IsrDrain", ISR_DRAIN_STACK_WORDS,
                                         nullptr, PRIORITY_ISR_WORKER, s_isrDrainStack, &s_isrDrainTcb);
    DMQ_ASSERT_TRUE(s_isrDrainHandle != nullptr);

    // 6. Start USART6 RX task
    s_uartRxHandle = xTaskCreateStatic(UartRxTask, "UartRx", UART_RX_STACK_WORDS,
                                       nullptr, PRIORITY_LINK, s_uartRxStack, &s_uartRxTcb);
    DMQ_ASSERT_TRUE(s_uartRxHandle != nullptr);

    // 7. Start TIM6 1 kHz hardware interrupt (inactive until CMD_START sets s_isrActive)
    if (HAL_TIM_Base_Start_IT(&htim6) != HAL_OK)
        StressFaultHalt("TIM6 Start_IT failed");

    // 8. Arm post-init heap allocation detector: every runtime allocation must
    //    come from static xallocator pools (s_postInitAllocs must remain 0).
    s_runtimeAllocArmed.store(1u, std::memory_order_release);

    BSP_LED_Off(LED3);
    BSP_LED_On(LED4);   // Green: ready & running

    // 9. Watchdog supervision loop
    vTaskPrioritySet(nullptr, PRIORITY_ISR_WORKER);
    for (;;) {
        Thread::WatchdogCheckAll();
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

// ---------------------------------------------------------------------------
// Clock (168 MHz) & Peripheral Initialization
// ---------------------------------------------------------------------------
void SystemClock_Config()
{
    RCC_OscInitTypeDef osc = {};
    RCC_ClkInitTypeDef clk = {};

    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

    osc.OscillatorType = RCC_OSCILLATORTYPE_HSE;
    osc.HSEState       = RCC_HSE_ON;
    osc.PLL.PLLState   = RCC_PLL_ON;
    osc.PLL.PLLSource  = RCC_PLLSOURCE_HSE;
    osc.PLL.PLLM       = 8;
    osc.PLL.PLLN       = 336;
    osc.PLL.PLLP       = RCC_PLLP_DIV2;
    osc.PLL.PLLQ       = 7;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK)
        StressFaultHalt("RCC OscConfig");

    clk.ClockType      = RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
    clk.SYSCLKSource   = RCC_SYSCLKSOURCE_PLLCLK;
    clk.AHBCLKDivider  = RCC_SYSCLK_DIV1;
    clk.APB1CLKDivider = RCC_HCLK_DIV4; // 42 MHz APB1 -> 84 MHz TIM6 clock
    clk.APB2CLKDivider = RCC_HCLK_DIV2; // 84 MHz APB2 -> USART6
    if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_5) != HAL_OK)
        StressFaultHalt("RCC ClockConfig");

    if (HAL_GetREVID() >= 0x1001)
        __HAL_FLASH_PREFETCH_BUFFER_ENABLE();
}

void MX_USART6_UART_Init()
{
    huart6.Instance          = USART6;
    huart6.Init.BaudRate     = DEFAULT_BAUD;
    huart6.Init.WordLength   = UART_WORDLENGTH_8B;
    huart6.Init.StopBits     = UART_STOPBITS_1;
    huart6.Init.Parity       = UART_PARITY_NONE;
    huart6.Init.Mode         = UART_MODE_TX_RX;
    huart6.Init.HwFlowCtl    = UART_HWCONTROL_NONE;
    huart6.Init.OverSampling = UART_OVERSAMPLING_16;
    if (HAL_UART_Init(&huart6) != HAL_OK)
        StressFaultHalt("USART6 HAL_UART_Init");
}

void MX_TIM6_Init()
{
    __HAL_RCC_TIM6_CLK_ENABLE();
    // APB1 timer clock = 84 MHz: 84 MHz / 84 = 1 MHz; period 1000 -> 1,000 Hz (1 ms)
    htim6.Instance               = TIM6;
    htim6.Init.Prescaler         = 84 - 1;
    htim6.Init.CounterMode       = TIM_COUNTERMODE_UP;
    htim6.Init.Period            = 1000 - 1;
    htim6.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
    if (HAL_TIM_Base_Init(&htim6) != HAL_OK)
        StressFaultHalt("TIM6 HAL_TIM_Base_Init");

    // Priority 7 >= configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY (5)
    HAL_NVIC_SetPriority(TIM6_DAC_IRQn, 7, 0);
    HAL_NVIC_EnableIRQ(TIM6_DAC_IRQn);
}

} // namespace

// ---------------------------------------------------------------------------
// HAL MSP & Interrupt Callbacks
// ---------------------------------------------------------------------------
extern "C" void HAL_UART_MspInit(UART_HandleTypeDef* uartHandle)
{
    if (uartHandle->Instance != USART6)
        return;

    __HAL_RCC_USART6_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();

    GPIO_InitTypeDef gpio = {};
    gpio.Pin       = GPIO_PIN_6 | GPIO_PIN_7;
    gpio.Mode      = GPIO_MODE_AF_PP;
    gpio.Pull      = GPIO_PULLUP;
    gpio.Speed     = GPIO_SPEED_FREQ_VERY_HIGH;
    gpio.Alternate = GPIO_AF8_USART6;
    HAL_GPIO_Init(GPIOC, &gpio);

#if defined(STRESS_UART_DMA)
    __HAL_RCC_DMA2_CLK_ENABLE();

    hdma_usart6_rx.Instance                 = DMA2_Stream1;
    hdma_usart6_rx.Init.Channel             = DMA_CHANNEL_5;
    hdma_usart6_rx.Init.Direction           = DMA_PERIPH_TO_MEMORY;
    hdma_usart6_rx.Init.PeriphInc           = DMA_PINC_DISABLE;
    hdma_usart6_rx.Init.MemInc              = DMA_MINC_ENABLE;
    hdma_usart6_rx.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
    hdma_usart6_rx.Init.MemDataAlignment    = DMA_MDATAALIGN_BYTE;
    hdma_usart6_rx.Init.Mode                = DMA_CIRCULAR;
    hdma_usart6_rx.Init.Priority            = DMA_PRIORITY_HIGH;
    hdma_usart6_rx.Init.FIFOMode            = DMA_FIFOMODE_DISABLE;
    if (HAL_DMA_Init(&hdma_usart6_rx) != HAL_OK)
        StressFaultHalt("USART6 RX DMA init");
    __HAL_LINKDMA(uartHandle, hdmarx, hdma_usart6_rx);

    hdma_usart6_tx.Instance                 = DMA2_Stream6;
    hdma_usart6_tx.Init.Channel             = DMA_CHANNEL_5;
    hdma_usart6_tx.Init.Direction           = DMA_MEMORY_TO_PERIPH;
    hdma_usart6_tx.Init.PeriphInc           = DMA_PINC_DISABLE;
    hdma_usart6_tx.Init.MemInc              = DMA_MINC_ENABLE;
    hdma_usart6_tx.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
    hdma_usart6_tx.Init.MemDataAlignment    = DMA_MDATAALIGN_BYTE;
    hdma_usart6_tx.Init.Mode                = DMA_NORMAL;
    hdma_usart6_tx.Init.Priority            = DMA_PRIORITY_MEDIUM;
    hdma_usart6_tx.Init.FIFOMode            = DMA_FIFOMODE_DISABLE;
    if (HAL_DMA_Init(&hdma_usart6_tx) != HAL_OK)
        StressFaultHalt("USART6 TX DMA init");
    __HAL_LINKDMA(uartHandle, hdmatx, hdma_usart6_tx);

    // Same rule as the UART: >= configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY
    HAL_NVIC_SetPriority(DMA2_Stream1_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(DMA2_Stream1_IRQn);
    HAL_NVIC_SetPriority(DMA2_Stream6_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(DMA2_Stream6_IRQn);
#endif

    // Priority 6 >= configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY (5)
    HAL_NVIC_SetPriority(USART6_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(USART6_IRQn);
}

#if defined(STRESS_UART_DMA)
extern "C" void DMA2_Stream1_IRQHandler(void)
{
    HAL_DMA_IRQHandler(&hdma_usart6_rx);
}

extern "C" void DMA2_Stream6_IRQHandler(void)
{
    HAL_DMA_IRQHandler(&hdma_usart6_tx);
}

// DMA reception reached `size` bytes into s_uartDmaRx (idle line, half or full)
extern "C" void HAL_UARTEx_RxEventCallback(UART_HandleTypeDef* huart, uint16_t size)
{
    if (g_uartTransportInstance && huart->Instance == USART6)
        g_uartTransportInstance->OnRxEvent(size);
}
#endif

extern "C" void USART6_IRQHandler(void)
{
    HAL_UART_IRQHandler(&huart6);
}

extern "C" void HAL_UART_RxCpltCallback(UART_HandleTypeDef* huart)
{
    if (g_uartTransportInstance && huart->Instance == USART6)
        g_uartTransportInstance->OnRxCplt();
}

extern "C" void HAL_UART_ErrorCallback(UART_HandleTypeDef* huart)
{
    if (g_uartTransportInstance && huart->Instance == USART6)
        g_uartTransportInstance->OnRxError();
}

// Wakes Stm32UartTransport's Send() the moment a frame is out (without it,
// Send() notices within 1 ms)
extern "C" void HAL_UART_TxCpltCallback(UART_HandleTypeDef* huart)
{
    if (g_uartTransportInstance && huart->Instance == USART6)
        g_uartTransportInstance->OnTxCplt();
}

extern "C" void TIM6_DAC_IRQHandler(void)
{
    HAL_TIM_IRQHandler(&htim6);
}

extern "C" void HAL_TIM_PeriodElapsedCallback(TIM_HandleTypeDef* htim)
{
    if (htim->Instance == TIM6 && s_isrActive.load(std::memory_order_relaxed) != 0u) {
        const uint32_t seq = s_isrSeqGen.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const bool inIsr   = (__get_IPSR() != 0u);
        s_isrRing.Push(seq);
        if (s_isrDelegate)
            s_isrDelegate->Post(seq, inIsr);
    }
}

// ---------------------------------------------------------------------------
// Fault & FreeRTOS Hooks
// ---------------------------------------------------------------------------
extern "C" DMQ_NORETURN void StressFaultHalt(const char* reason)
{
    printf("FAULT: %s\n", reason ? reason : "?");
    __disable_irq();
    BSP_LED_Off(LED4);
    BSP_LED_On(LED5);   // Red LED = fault
    for (;;) {}
}

namespace dmq::util {
DMQ_NORETURN void FaultHandler(const char* file, unsigned short) { StressFaultHalt(file); }
void InstallCrashHandlers() {}
}
extern "C" DMQ_NORETURN void FaultHandler(const char* file, unsigned short) { StressFaultHalt(file); }
extern "C" DMQ_NORETURN void WatchdogHandler(const char* name)              { StressFaultHalt(name); }
extern "C" void InstallCrashHandlers()                                      {}

extern "C" {

void vAssertCalled(const char* pcFile, unsigned long)
{
    StressFaultHalt(pcFile);
}

void vApplicationMallocFailedHook(void)
{
    StressFaultHalt("FreeRTOS malloc failed");
}

void vApplicationStackOverflowHook(TaskHandle_t, char* pcTaskName)
{
    StressFaultHalt(pcTaskName);
}

void vApplicationGetIdleTaskMemory(StaticTask_t** ppxIdleTaskTCBBuffer,
                                   StackType_t**  ppxIdleTaskStackBuffer,
                                   uint32_t*      pulIdleTaskStackSize)
{
    static StaticTask_t xIdleTaskTCB;
    static StackType_t  uxIdleTaskStack[configMINIMAL_STACK_SIZE];
    *ppxIdleTaskTCBBuffer   = &xIdleTaskTCB;
    *ppxIdleTaskStackBuffer = uxIdleTaskStack;
    *pulIdleTaskStackSize   = configMINIMAL_STACK_SIZE;
}

void vApplicationGetTimerTaskMemory(StaticTask_t** ppxTimerTaskTCBBuffer,
                                    StackType_t**  ppxTimerTaskStackBuffer,
                                    uint32_t*      pulTimerTaskStackSize)
{
    static StaticTask_t xTimerTaskTCB;
    static StackType_t  uxTimerTaskStack[configTIMER_TASK_STACK_DEPTH];
    *ppxTimerTaskTCBBuffer   = &xTimerTaskTCB;
    *ppxTimerTaskStackBuffer = uxTimerTaskStack;
    *pulTimerTaskStackSize   = configTIMER_TASK_STACK_DEPTH;
}

} // extern "C"

// ---------------------------------------------------------------------------
// main()
// ---------------------------------------------------------------------------
int main(void)
{
    HAL_Init();
    HAL_NVIC_SetPriorityGrouping(NVIC_PRIORITYGROUP_4);
    SystemClock_Config();

    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_GPIOD_CLK_ENABLE();
    __HAL_RCC_GPIOH_CLK_ENABLE();

    BSP_LED_Init(LED3);
    BSP_LED_Init(LED4);
    BSP_LED_Init(LED5);
    BSP_LED_Init(LED6);
    BSP_LED_On(LED3);   // Orange: booting

    setvbuf(stdout, nullptr, _IONBF, 0);

    MX_USART6_UART_Init();
    MX_TIM6_Init();

    static StaticTimer_t sysTimerBuf;
    TimerHandle_t sysTimer = xTimerCreateStatic("SysTimer", pdMS_TO_TICKS(10),
                                                pdTRUE, nullptr, SysTimerCallback, &sysTimerBuf);
    configASSERT(sysTimer && xTimerStart(sysTimer, 0) == pdPASS);

    TaskHandle_t startup = xTaskCreateStatic(StartupTask, "Startup", STARTUP_STACK_WORDS,
                                             nullptr, configMAX_PRIORITIES - 1,
                                             s_startupStack, &s_startupTcb);
    configASSERT(startup != nullptr);

    vTaskStartScheduler();
    StressFaultHalt("vTaskStartScheduler returned");
}
