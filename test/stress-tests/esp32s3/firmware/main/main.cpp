/// @file main.cpp
/// @brief ESP32-S3-DevKitC-1 (N8R8) Comms + Dual-Core SMP + Hardware ISR Stress Test.
///
/// @details
/// Full-speed pipeline exercising ESP-IDF FreeRTOS SMP, Wi-Fi lwIP UDP,
/// DelegateMQ DataBus, DMQ_ALLOCATOR (xallocator), SetCoreAffinity(),
/// IsrDelegate, SpscRing, and Thread watchdogs simultaneously:
///
///   Host (Windows/Linux UDP)
///     <==> Core 0: NetRx task + NetTx thread (Wi-Fi lwIP UDP + DataBus Participant)
///     <==> Core 1: Worker1A + Worker1B threads (SetCoreAffinity(1<<1), DataBus)
///
///   Concurrent 1 kHz hardware timer interrupt (ESP_TIMER_ISR):
///     - Posts (seq, xPortInIsrContext()) via dmq::util::IsrDelegate -> Core 1 IsrWorker
///     - Pushes seq into lock-free dmq::util::SpscRing<uint32_t, 64> -> Core 1 IsrDrainTask
///     - Verifies strict monotonicity, true ISR entry, and Core 1 affinity under full load.

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/util/IsrDelegate.h"
#include "delegate-mq/extras/util/SpscRing.h"
#include "StressProtocol.h"
#include "Wifi.h"
#include "BackpressureUdpTransport.h"

#include "sdkconfig.h"
#include "esp_chip_info.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace dmq::transport;
using namespace dmq::databus;
using namespace dmq::serialization::serializer;
using namespace esp32stress;

namespace {

constexpr uint32_t ISR_HZ                = 1000;
constexpr uint32_t WIFI_TIMEOUT_MS       = 30000;
constexpr size_t   WORKER_QUEUE_SIZE     = 32;
constexpr size_t   NET_TX_QUEUE_SIZE     = 32;
constexpr uint32_t QUEUE_TIMEOUT_MS      = 500;
constexpr uint32_t REPORT_PERIOD_MS      = 5000;

// Transports
UdpTransport             s_udpSub;
UdpTransport             s_udpPubRaw;
BackpressureUdpTransport s_udpPub(s_udpPubRaw);

// Pinned threads (Core 0: NetTx; Core 1: Worker1A, Worker1B, IsrWorker)
Thread s_netTxThread("NetTx",     NET_TX_QUEUE_SIZE, FullPolicy::TIMEOUT, std::chrono::milliseconds(QUEUE_TIMEOUT_MS));
Thread s_worker1A   ("Worker1A",  WORKER_QUEUE_SIZE, FullPolicy::TIMEOUT, std::chrono::milliseconds(QUEUE_TIMEOUT_MS));
Thread s_worker1B   ("Worker1B",  WORKER_QUEUE_SIZE, FullPolicy::TIMEOUT, std::chrono::milliseconds(QUEUE_TIMEOUT_MS));
Thread s_isrWorker  ("IsrWorker", 32,                FullPolicy::DROP);

// Session state
std::atomic<uint32_t> s_sessionId{ 0 };
std::atomic<bool>     s_sessionActive{ false };
std::atomic<bool>     s_hostConfigured{ false };

// Core 0 counters
std::atomic<uint32_t> s_core0Rx{ 0 };
std::atomic<uint32_t> s_core0Tx{ 0 };
std::atomic<uint32_t> s_core0QueueDrop{ 0 };
std::atomic<uint32_t> s_core0CrcErr{ 0 };
std::atomic<uint32_t> s_core0WrongCore{ 0 };

// Core 1 counters
std::atomic<uint32_t> s_core1Rx{ 0 };
std::atomic<uint32_t> s_core1Tx{ 0 };
std::atomic<uint32_t> s_core1QueueDrop{ 0 };
std::atomic<uint32_t> s_core1CrcErr{ 0 };
std::atomic<uint32_t> s_core1WrongCore{ 0 };
std::atomic<bool>     s_core1RecentBP{ false };

// 1 kHz Hardware Timer ISR -> IsrDelegate + SpscRing state
IsrDelegate<void(uint32_t, bool)>* s_isrDelegate = nullptr;
SpscRing<uint32_t, 64>             s_spscRing;
SemaphoreHandle_t                  s_isrDrainSem = nullptr;
esp_timer_handle_t                 s_isrTimer    = nullptr;

std::atomic<uint32_t> s_isrTicks{ 0 };
std::atomic<uint32_t> s_isrDelivered{ 0 };
std::atomic<uint32_t> s_isrQueueDrop{ 0 };
std::atomic<uint32_t> s_isrBadOrder{ 0 };
uint32_t              s_isrLastSeq = 0;

std::atomic<uint32_t> s_spscPopped{ 0 };
std::atomic<uint32_t> s_spscBadOrder{ 0 };
uint32_t              s_spscLastSeq = 0;

// ---------------------------------------------------------------------------
// Hardware Timer ISR (1 kHz, ESP_TIMER_ISR)
// ---------------------------------------------------------------------------
void IRAM_ATTR WakeIsrDrainFromIsr()
{
    if (s_isrDrainSem) {
        BaseType_t woken = pdFALSE;
        xSemaphoreGiveFromISR(s_isrDrainSem, &woken);
        if (woken == pdTRUE)
            portYIELD_FROM_ISR();
    }
}

void IRAM_ATTR OnHwTimerIsr(void*)
{
    if (!s_sessionActive.load(std::memory_order_relaxed))
        return;

    const uint32_t seq = s_isrTicks.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool inIsr   = (xPortInIsrContext() != 0);

    if (s_isrDelegate)
        s_isrDelegate->Post(seq, inIsr);
    s_spscRing.Push(seq);

    WakeIsrDrainFromIsr();
}

void OnIsrWork(uint32_t seq, bool fromIsr)
{
    if (!s_sessionActive.load(std::memory_order_relaxed))
        return;

    if (!fromIsr || seq <= s_isrLastSeq || xPortGetCoreID() != 1)
        s_isrBadOrder.fetch_add(1, std::memory_order_relaxed);
    else
        s_isrLastSeq = seq;

    s_isrDelivered.fetch_add(1, std::memory_order_relaxed);
}

void IsrDrainTask(void*)
{
    uint32_t batch[32];
    for (;;)
    {
        xSemaphoreTake(s_isrDrainSem, pdMS_TO_TICKS(10));
        IsrDelegates::ProcessAll();

        while (size_t n = s_spscRing.PopN(batch, 32))
        {
            if (!s_sessionActive.load(std::memory_order_relaxed))
                continue;
            for (size_t i = 0; i < n; ++i)
            {
                if (batch[i] <= s_spscLastSeq)
                    s_spscBadOrder.fetch_add(1, std::memory_order_relaxed);
                else
                    s_spscLastSeq = batch[i];
                s_spscPopped.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Memory & stack telemetry helpers
// ---------------------------------------------------------------------------
uint32_t MeasureXallocPeakBytes()
{
    XallocPoolStats pools[dmq::XALLOC_MAX_POOLS];
    size_t count = xalloc_get_pool_stats(pools, dmq::XALLOC_MAX_POOLS);
    uint32_t total = 0;
    for (size_t i = 0; i < count; ++i)
        total += pools[i].blockSize * pools[i].peakBlocks;
    return total;
}

uint32_t MeasureMinThreadStackFree()
{
    uint32_t minB = UINT32_MAX;
    Thread* threads[] = { &s_netTxThread, &s_worker1A, &s_worker1B, &s_isrWorker };
    for (Thread* t : threads)
    {
        size_t freeB = t->GetStackFreeMin();
        if (freeB != dmq::STACK_UNKNOWN && freeB < minB)
            minB = static_cast<uint32_t>(freeB);
    }
    return (minB == UINT32_MAX) ? 0 : minB;
}

void ResetSessionCounters()
{
    s_core0Rx.store(0);
    s_core0Tx.store(0);
    s_core0QueueDrop.store(0);
    s_core0CrcErr.store(0);
    s_core0WrongCore.store(0);
    s_udpPub.ResetCounters();

    s_core1Rx.store(0);
    s_core1Tx.store(0);
    s_core1QueueDrop.store(0);
    s_core1CrcErr.store(0);
    s_core1WrongCore.store(0);
    s_core1RecentBP.store(false);

    s_isrTicks.store(0);
    s_isrDelivered.store(0);
    s_isrQueueDrop.store(0);
    s_isrBadOrder.store(0);
    s_isrLastSeq = 0;

    // Drain any stale entries in SpscRing before restarting
    uint32_t dummy[32];
    while (s_spscRing.PopN(dummy, 32) > 0) {}
    s_spscPopped.store(0);
    s_spscBadOrder.store(0);
    s_spscLastSeq = 0;
}

void FillAckStats(StressControlAck& ack, uint32_t sessId, uint16_t cmd)
{
    ack.sessionId        = sessId;
    ack.command          = cmd;
    ack.reserved         = 0;

    ack.core0RxCount     = s_core0Rx.load();
    ack.core0TxCount     = s_core0Tx.load();
    ack.core0UdpRetry    = s_udpPub.GetRetryCount();
    ack.core0QueueDrop   = s_core0QueueDrop.load();
    ack.core0CrcErr      = s_core0CrcErr.load();
    ack.core0WrongCore   = s_core0WrongCore.load();

    ack.core1RxCount     = s_core1Rx.load();
    ack.core1TxCount     = s_core1Tx.load();
    ack.core1QueueDrop   = s_core1QueueDrop.load();
    ack.core1CrcErr      = s_core1CrcErr.load();
    ack.core1WrongCore   = s_core1WrongCore.load();

    const uint32_t ticks = s_isrTicks.load();
    const uint32_t deliv = s_isrDelivered.load();
    const uint32_t pop   = s_spscPopped.load();
    ack.isrTicks         = ticks;
    ack.isrDelivered     = deliv;
    ack.isrDropped       = (ticks > deliv) ? (ticks - deliv) : 0;
    ack.isrBadOrder      = s_isrBadOrder.load();
    ack.spscPopped       = pop;
    ack.spscDropped      = (ticks > pop) ? (ticks - pop) : 0;
    ack.spscBadOrder     = s_spscBadOrder.load();

    ack.freeHeapBytes    = static_cast<uint32_t>(esp_get_free_heap_size());
    ack.minFreeHeapBytes = static_cast<uint32_t>(esp_get_minimum_free_heap_size());
    ack.xallocPeakBytes  = MeasureXallocPeakBytes();
    ack.minStackFreeB    = MeasureMinThreadStackFree();
}

// ---------------------------------------------------------------------------
// Core 1 worker handler (runs on Worker1A and Worker1B, pinned to Core 1)
// ---------------------------------------------------------------------------
void OnCore1Packet(const StressPacket& incoming)
{
    if (xPortGetCoreID() != 1)
        s_core1WrongCore.fetch_add(1, std::memory_order_relaxed);

    if (incoming.sessionId != s_sessionId.load(std::memory_order_relaxed))
        return;

    const uint32_t rx = s_core1Rx.fetch_add(1, std::memory_order_relaxed) + 1;

    if (!incoming.VerifyPing()) {
        s_core1CrcErr.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    StressPacket pong = incoming;
    const bool bp = s_core1RecentBP.exchange(false, std::memory_order_relaxed);
    pong.TransformOnCore1(rx, bp);
    if (s_udpPub.ConsumeRecentBP())
        pong.flags |= FLAG_CORE0_BACKPRESSURE;

    s_core1Tx.fetch_add(1, std::memory_order_relaxed);
    s_core0Tx.fetch_add(1, std::memory_order_relaxed);

    // Publish pong: Participant's NetTx thread (Core 0) serializes and sends over Wi-Fi UDP
    DataBus::Publish<StressPacket>(TOPIC_PONG, pong);
}

// ---------------------------------------------------------------------------
// Core 0 UDP receive task (pinned to Core 0 alongside Wi-Fi/lwIP)
// ---------------------------------------------------------------------------
Participant* s_udpParticipant = nullptr;

void NetRxTask(void*)
{
    for (;;)
    {
        if (s_udpParticipant)
            s_udpParticipant->ProcessIncoming();
        else
            vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void PrintTasks()
{
    char buf[1024];
    vTaskList(buf);
    printf("\nTask             State  Prio  StackFree  Num  Core\n");
    printf("---------------------------------------------------\n");
    printf("%s\n", buf);
}

} // namespace

extern "C" void app_main(void)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    dmq::Init();

    esp_chip_info_t chip = {};
    esp_chip_info(&chip);
    printf("\n=============================================================\n");
    printf("ESP32-S3 Comms + Dual-Core SMP + Hardware ISR Stress Test\n");
    printf("Chip: ESP32-S3 (%d cores, rev %d.%d) | Free heap: %lu B\n",
           chip.cores, chip.revision / 100, chip.revision % 100,
           static_cast<unsigned long>(esp_get_free_heap_size()));
    printf("=============================================================\n");

    if (!StartWifi(WIFI_TIMEOUT_MS)) {
        printf("ERROR: Wi-Fi connection failed; halting.\n");
        for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
    }

    // Open UDP SUB socket (short recv timeout so task stays responsive; no auto-ACKs)
    if (s_udpSub.Create(UdpTransport::Type::SUB, "0.0.0.0", BOARD_UDP_PORT) != 0) {
        printf("ERROR: failed to bind UDP SUB port %u\n", BOARD_UDP_PORT);
        for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    s_udpSub.SetSendTransport(nullptr);
    s_udpSub.SetRecvTimeout(std::chrono::milliseconds(20));

    // Pin threads to explicit cores and keep priorities below ESP-IDF's
    // lwIP (tiT=18), sys_evt (20), esp_timer (22), and wifi (23) tasks.
    s_netTxThread.SetCoreAffinity(1u << 0);  // Core 0 (with Wi-Fi/lwIP)
    s_worker1A.SetCoreAffinity(1u << 1);     // Core 1
    s_worker1B.SetCoreAffinity(1u << 1);     // Core 1
    s_isrWorker.SetCoreAffinity(1u << 1);    // Core 1

    s_netTxThread.SetPriority(ThreadPriority::NORMAL);
    s_worker1A.SetPriority(ThreadPriority::NORMAL);
    s_worker1B.SetPriority(ThreadPriority::NORMAL);
    s_isrWorker.SetPriority(ThreadPriority::ABOVE_NORMAL);

    s_netTxThread.SetDroppedHandler(MakeDelegate(std::function<void(size_t)>([](size_t) {
        s_core0QueueDrop.fetch_add(1, std::memory_order_relaxed);
    })));
    auto c1Drop = MakeDelegate(std::function<void(size_t)>([](size_t) {
        s_core1QueueDrop.fetch_add(1, std::memory_order_relaxed);
        s_core1RecentBP.store(true, std::memory_order_relaxed);
    }));
    s_worker1A.SetDroppedHandler(c1Drop);
    s_worker1B.SetDroppedHandler(c1Drop);
    s_isrWorker.SetDroppedHandler(MakeDelegate(std::function<void(size_t)>([](size_t) {
        s_isrQueueDrop.fetch_add(1, std::memory_order_relaxed);
    })));

    DMQ_ASSERT_TRUE(s_netTxThread.CreateThread(std::chrono::seconds(10)));
    DMQ_ASSERT_TRUE(s_worker1A.CreateThread(std::chrono::seconds(10)));
    DMQ_ASSERT_TRUE(s_worker1B.CreateThread(std::chrono::seconds(10)));
    DMQ_ASSERT_TRUE(s_isrWorker.CreateThread(std::chrono::seconds(10)));

    // Set up 1 kHz hardware timer ISR (ESP_TIMER_ISR) -> IsrDelegate + SpscRing
    static IsrDelegate<void(uint32_t, bool)> isrPost(MakeDelegate(&OnIsrWork, s_isrWorker));
    s_isrDelegate = &isrPost;
    s_isrDrainSem = xSemaphoreCreateBinary();
    DMQ_ASSERT_TRUE(s_isrDrainSem != nullptr);
    IsrDelegates::SetPostHandler(&WakeIsrDrainFromIsr);
    xTaskCreatePinnedToCore(IsrDrainTask, "IsrDrain", 4096, nullptr, 13, nullptr, 1);

    esp_timer_create_args_t timerArgs = {};
    timerArgs.callback        = &OnHwTimerIsr;
    timerArgs.dispatch_method = ESP_TIMER_ISR;
    timerArgs.name            = "stress-isr";
    ESP_ERROR_CHECK(esp_timer_create(&timerArgs, &s_isrTimer));

    // Serializers & DataBus Participants (separate PUB and SUB transports)
    static Serializer<void(StressControl)>    serCtrl;
    static Serializer<void(StressControlAck)> serCtrlAck;
    static Serializer<void(StressPacket)>     serPacket;

    static Participant udpPubParticipant(s_udpPub);
    udpPubParticipant.SetSendThread(&s_netTxThread);
    udpPubParticipant.AddRemoteTopic(TOPIC_CONTROL_ACK, RID_CONTROL_ACK);
    udpPubParticipant.AddRemoteTopic(TOPIC_PONG, RID_PONG);
    DataBus::AddParticipant(std::shared_ptr<Participant>(&udpPubParticipant, [](Participant*) {}));
    DataBus::RegisterSerializer<StressControlAck>(TOPIC_CONTROL_ACK, serCtrlAck);
    DataBus::RegisterSerializer<StressPacket>(TOPIC_PONG, serPacket);

    static Participant udpSubParticipant(s_udpSub);
    udpSubParticipant.SetSeqHistoryExpiry(std::chrono::milliseconds(200));
    s_udpParticipant = &udpSubParticipant;
    DataBus::AddIncomingTopic<StressControl>(TOPIC_CONTROL, RID_CONTROL, udpSubParticipant, serCtrl);
    DataBus::AddIncomingTopic<StressPacket>(TOPIC_PING, RID_PING, udpSubParticipant, serPacket);

    // Core 1 worker subscriptions (async on Worker1A and Worker1B)
    static auto connCore1A = DataBus::Subscribe<StressPacket>(
        TOPIC_CORE1_A, MakeDelegate(&OnCore1Packet), &s_worker1A);
    static auto connCore1B = DataBus::Subscribe<StressPacket>(
        TOPIC_CORE1_B, MakeDelegate(&OnCore1Packet), &s_worker1B);

    // Core 0 control handler (runs inline on NetRxTask pinned to Core 0)
    static auto connCtrl = DataBus::Subscribe<StressControl>(
        TOPIC_CONTROL, [](const StressControl& ctrl) {
            if (xPortGetCoreID() != 0)
                s_core0WrongCore.fetch_add(1, std::memory_order_relaxed);

            if (ctrl.command == CMD_START) {
                char hostIpStr[20];
                snprintf(hostIpStr, sizeof(hostIpStr), "%u.%u.%u.%u",
                         ctrl.hostIp[0], ctrl.hostIp[1], ctrl.hostIp[2], ctrl.hostIp[3]);

                // Stop any previous ISR cleanly
                s_sessionActive.store(false, std::memory_order_release);
                esp_timer_stop(s_isrTimer);
                vTaskDelay(pdMS_TO_TICKS(10));

                if (s_udpPubRaw.Create(UdpTransport::Type::PUB, hostIpStr, ctrl.hostPort) != 0) {
                    printf("[Core0] ERROR: failed to open UDP PUB -> %s:%u\n", hostIpStr, ctrl.hostPort);
                    return;
                }
                s_hostConfigured.store(true);
                ResetSessionCounters();
                s_sessionId.store(ctrl.sessionId, std::memory_order_release);
                s_sessionActive.store(true, std::memory_order_release);

                // Start 1 kHz hardware timer ISR
                ESP_ERROR_CHECK(esp_timer_start_periodic(s_isrTimer, 1000000 / ISR_HZ));

                printf("[Core0] Session 0x%08lx START -> host %s:%u (1 kHz ISR active)\n",
                       static_cast<unsigned long>(ctrl.sessionId), hostIpStr, ctrl.hostPort);

                StressControlAck ack;
                FillAckStats(ack, ctrl.sessionId, CMD_START);
                DataBus::Publish<StressControlAck>(TOPIC_CONTROL_ACK, ack);
            } else if (ctrl.command == CMD_STOP) {
                // Stop 1 kHz ISR and let final Core 1 work + ISR posts drain
                s_sessionActive.store(false, std::memory_order_release);
                esp_timer_stop(s_isrTimer);
                vTaskDelay(pdMS_TO_TICKS(30));

                StressControlAck ack;
                FillAckStats(ack, ctrl.sessionId, CMD_STOP);
                printf("[Core0] Session 0x%08lx STOP (c0=%lu/%lu c1=%lu/%lu isr=%lu/%lu spsc=%lu udpBP=%lu heapMin=%lu)\n",
                       static_cast<unsigned long>(ctrl.sessionId),
                       static_cast<unsigned long>(ack.core0RxCount),
                       static_cast<unsigned long>(ack.core0TxCount),
                       static_cast<unsigned long>(ack.core1RxCount),
                       static_cast<unsigned long>(ack.core1TxCount),
                       static_cast<unsigned long>(ack.isrDelivered),
                       static_cast<unsigned long>(ack.isrTicks),
                       static_cast<unsigned long>(ack.spscPopped),
                       static_cast<unsigned long>(ack.core0UdpRetry),
                       static_cast<unsigned long>(ack.minFreeHeapBytes));

                if (s_hostConfigured.load())
                    DataBus::Publish<StressControlAck>(TOPIC_CONTROL_ACK, ack);
            }
        });

    // Core 0 ping handler (runs inline on NetRxTask pinned to Core 0)
    static auto connPing = DataBus::Subscribe<StressPacket>(
        TOPIC_PING, [](const StressPacket& incoming) {
            if (xPortGetCoreID() != 0)
                s_core0WrongCore.fetch_add(1, std::memory_order_relaxed);

            if (!s_sessionActive.load(std::memory_order_relaxed))
                return;
            if (incoming.sessionId != s_sessionId.load(std::memory_order_relaxed))
                return;

            const uint32_t rx = s_core0Rx.fetch_add(1, std::memory_order_relaxed) + 1;
            if (!incoming.VerifyPing()) {
                s_core0CrcErr.fetch_add(1, std::memory_order_relaxed);
                return;
            }

            StressPacket fwd = incoming;
            fwd.core0Count = rx;
            fwd.flags |= FLAG_CORE0_STAMPED;

            // Alternate packets across the two Core 1 worker threads for real SMP contention
            if ((fwd.seq & 1u) == 0u)
                DataBus::Publish<StressPacket>(TOPIC_CORE1_A, fwd);
            else
                DataBus::Publish<StressPacket>(TOPIC_CORE1_B, fwd);
        });

    // Launch UDP RX task pinned to Core 0 (below tiT=18 / wifi=23)
    xTaskCreatePinnedToCore(NetRxTask, "NetRx", 8192, nullptr, 12, nullptr, 0);

    PrintTasks();
    printf("ESP32S3 STRESS READY IP=%s PORT=%u\n", WifiAddress(), BOARD_UDP_PORT);

    // Main loop: periodic DelegateMQ timers + thread watchdog checks + 5 s telemetry
    uint32_t lastRx = 0;
    int64_t  lastReportUs = esp_timer_get_time();
    for (;;)
    {
        Timer::ProcessTimers();
        Thread::WatchdogCheckAll();
        vTaskDelay(pdMS_TO_TICKS(10));

        const int64_t nowUs = esp_timer_get_time();
        const int64_t dtUs  = nowUs - lastReportUs;
        if (dtUs >= static_cast<int64_t>(REPORT_PERIOD_MS) * 1000LL)
        {
            lastReportUs = nowUs;
            const uint32_t rx = s_core0Rx.load();
            if (rx != lastRx) {
                const uint32_t delta = rx - lastRx;
                lastRx = rx;
                const uint32_t rate = static_cast<uint32_t>((static_cast<uint64_t>(delta) * 1000000ULL) / static_cast<uint64_t>(dtUs));
                printf("[Core0/1] rx=%lu tx=%lu rate=%lu rt/s udpBP=%lu isr=%lu/%lu heap=%lu B\n",
                       static_cast<unsigned long>(rx),
                       static_cast<unsigned long>(s_core0Tx.load()),
                       static_cast<unsigned long>(rate),
                       static_cast<unsigned long>(s_udpPub.GetRetryCount()),
                       static_cast<unsigned long>(s_isrDelivered.load()),
                       static_cast<unsigned long>(s_isrTicks.load()),
                       static_cast<unsigned long>(esp_get_free_heap_size()));
            }
        }
    }
}
