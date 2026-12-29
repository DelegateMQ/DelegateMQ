/// @file amp_cm7.cpp
/// NUCLEO-H755ZI-Q, Cortex-M7: side A of the link to the Cortex-M4 (amp.h),
/// checked before the test suite (BspBeforeTests(), os/freertos-bare-metal's
/// bsp.h), then closed, so nothing of it runs during the suite.
///
/// The M7 calls SetBlink(Command) on the M4 and checks every Telemetry it gets
/// back: one call at a time (the round trip, timed with the cycle counter),
/// then a burst of as many calls as the M4's ring holds, sent back to back.

#include "amp.h"
#include "delegate-mq/port/transport/shm-ring/Stm32HsemSignal.h"
#include "bsp.h"
#include "stm32h7xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include <atomic>
#include <cstdio>
#include <cstring>

using namespace dmq;
namespace raw = dmq::serialization::raw;

namespace {

constexpr uint32_t CALLS = 200;             // one at a time
constexpr uint32_t BURST = dmq::SHM_SLOT_COUNT;   // all at once: fills the M4's ring
constexpr uint32_t CPU_MHZ = 400;

raw::Serializer<void(amp::Command)> s_commandSer;
raw::Serializer<void(amp::Telemetry)> s_telemetrySer;

dmq::transport::Stm32HsemSignal s_signal(amp::HSEM_DOORBELL_M7, amp::HSEM_DOORBELL_M4);
amp::Transport s_transport;

// Written by the receive task, read by the test task: after the reply
// semaphore, or (s_last) after an acquire load of s_replies, which the receive
// task increments with release after writing s_last
StaticSemaphore_t s_replySemBuffer;
SemaphoreHandle_t s_replySem = nullptr;
std::atomic<uint32_t> s_replies{ 0 };
volatile uint32_t s_badReplies = 0;
volatile uint32_t s_expectSeq = 0;
volatile uint32_t s_expectBlink = 0;
volatile uint32_t s_lastRttCycles = 0;
amp::Telemetry s_last{};
std::atomic<bool> s_recvRun{ true };
bool s_recvStarted = false;
StaticSemaphore_t s_recvDoneBuffer;
SemaphoreHandle_t s_recvDone = nullptr;   // given by the receive task as it ends
volatile int s_remoteErrors = 0;

void OnTelemetry(amp::Telemetry t)
{
    // Runs on the receive task. Replies come in order: each must answer the
    // next command expected.
    if (t.seq != s_expectSeq || t.blinkMs != s_expectBlink)
        s_badReplies = s_badReplies + 1;
    s_lastRttCycles = DWT->CYCCNT - t.sentCycles;
    s_last = t;
    s_expectSeq = s_expectSeq + 1;
    // One writer (this task): no read-modify-write needed
    s_replies.store(s_replies.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    xSemaphoreGive(s_replySem);
}

void OnRemoteError(DelegateRemoteId id, DelegateError err, DelegateErrorAux aux)
{
    if (err != DelegateError::SUCCESS) {
        s_remoteErrors = s_remoteErrors + 1;
        printf("  [Error] remote id %u: error %d (%d)\n", static_cast<unsigned>(id),
               static_cast<int>(err), static_cast<int>(aux));
    }
}

DelegateFreeRemote<void(amp::Telemetry)> s_telemetry(&OnTelemetry, amp::TELEMETRY_ID);

void ReceiveTask(void*)
{
    // Each Receive() sleeps on the doorbell until the M4 sends (up to the
    // receive timeout)
    while (s_recvRun.load(std::memory_order_acquire)) {
        dmq::transport::DmqHeader header;
        ByteReader is;
        if (s_transport.Receive(is, header) == 0 && header.GetId() == amp::TELEMETRY_ID)
            s_telemetry.Invoke(is);
    }
    xSemaphoreGive(s_recvDone);
    vTaskDelete(nullptr);
}

void StartCycleCounter()
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->LAR = 0xC5ACCE55;      // the Cortex-M7's DWT is locked at reset
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

uint32_t CyclesToUs(uint32_t cycles) { return cycles / CPU_MHZ; }

bool PrintM4Fault()
{
    const amp::M4Fault& f = amp::GetShared().m4Fault;
    if (f.magic != amp::M4Fault::FAULT_MAGIC)
        return false;
    char file[sizeof f.file + 1];
    memcpy(file, const_cast<const char*>(f.file), sizeof f.file);
    file[sizeof f.file] = '\0';
    printf("  [Error] the Cortex-M4 faulted: %s line %lu\n", file, static_cast<unsigned long>(f.line));
    return true;
}

} // namespace

/// Before the M4 is released (main.c): no stale link or fault record from the
/// last run, as SRAM4 keeps its contents over a reset. The M4 attaches once
/// side A's Create() initializes the block.
extern "C" void AmpPrepare(void)
{
    amp::Shared& shared = amp::GetShared();
    shared.block.magic.store(0, std::memory_order_relaxed);
    shared.m4Fault.magic = 0;
    shared.m4SendErrors = 0;
    // SRAM4 is Normal memory, the HSEM that releases the M4 Device memory: the
    // clears must reach SRAM4 before the M4 can run
    __DSB();
}

static int RunLinkTest();

extern "C" int BspBeforeTests(void)
{
    const int status = RunLinkTest();

    // Nothing of the link left running during the suite: the receive task
    // ends within one receive timeout (DMQ_SHM_RECV_TIMEOUT_MS), then this
    // side closes and the doorbell interrupt goes off. The M4 stays idle.
    if (s_recvStarted) {
        s_recvRun.store(false, std::memory_order_release);
        xSemaphoreTake(s_recvDone, portMAX_DELAY);
    }
    s_transport.Close();
    s_signal.Stop();
    return status;
}

static int RunLinkTest()
{
    printf("\n[AMP] Cortex-M7 <-> Cortex-M4: remote delegates over shared memory (SRAM4, HSEM):\n");
    StartCycleCounter();
    s_replySem = xSemaphoreCreateBinaryStatic(&s_replySemBuffer);
    s_recvDone = xSemaphoreCreateBinaryStatic(&s_recvDoneBuffer);
    s_telemetry.SetSerializer(&s_telemetrySer);
    s_telemetry.SetErrorHandler(MakeDelegate(&OnRemoteError));

    s_signal.Start();
    if (s_transport.Create(amp::GetShared().block, amp::Transport::Side::A, &s_signal) != 0) {
        printf("  [Error] can't open side A\n");
        return 5;
    }
    s_transport.SetSendTransport(nullptr);     // no ACKs: no TransportMonitor on this link
    if (xTaskCreate(ReceiveTask, "AmpRx", 1024, nullptr, 3, nullptr) != pdPASS) {
        printf("  [Error] can't create the receive task\n");
        return 5;
    }
    s_recvStarted = true;

    RemoteChannel<void(amp::Command)> setBlink(s_transport, s_commandSer, amp::SET_BLINK_ID);
    setBlink.SetErrorHandler(MakeDelegate(&OnRemoteError));

    // The M4 has been waiting since boot; it attaches within a few ms
    for (int i = 0; i < 100 && !s_transport.IsPeerOpen(); i++)
        vTaskDelay(pdMS_TO_TICKS(10));
    if (!s_transport.IsPeerOpen()) {
        if (!PrintM4Fault())
            printf("  [Error] the Cortex-M4 didn't attach\n");
        return 5;
    }
    printf("  -> the Cortex-M4 attached (side B)\n");

    int status = 0;

    // One call at a time: each Telemetry must answer its Command
    uint32_t minRtt = UINT32_MAX, maxRtt = 0;
    uint64_t sumRtt = 0;
    uint32_t timeouts = 0;
    for (uint32_t seq = 0; seq < CALLS; seq++) {
        const uint32_t blink = (seq / 50) % 2 ? 100 : 250;
        s_expectBlink = blink;
        setBlink(amp::Command{ seq, blink, DWT->CYCCNT });
        if (xSemaphoreTake(s_replySem, pdMS_TO_TICKS(100)) != pdTRUE) {
            timeouts++;
            s_expectSeq = seq + 1;
            continue;
        }
        const uint32_t rtt = s_lastRttCycles;
        minRtt = rtt < minRtt ? rtt : minRtt;
        maxRtt = rtt > maxRtt ? rtt : maxRtt;
        sumRtt += rtt;
    }
    const uint32_t answered = CALLS - timeouts;
    printf("  -> %lu calls, %lu answered; round trip min %lu us, avg %lu us, max %lu us\n",
           static_cast<unsigned long>(CALLS), static_cast<unsigned long>(answered),
           static_cast<unsigned long>(answered ? CyclesToUs(minRtt) : 0),
           static_cast<unsigned long>(answered ? CyclesToUs(static_cast<uint32_t>(sumRtt / answered)) : 0),
           static_cast<unsigned long>(CyclesToUs(maxRtt)));
    if (timeouts != 0 || s_badReplies != 0) {
        printf("  [Error] %lu calls unanswered, %lu wrong answers\n",
               static_cast<unsigned long>(timeouts), static_cast<unsigned long>(s_badReplies));
        status = 5;
    }

    // A burst: as many calls as the M4's ring holds, sent before any answer
    // comes back. Every one must arrive, and be answered in order.
    const uint32_t before = s_replies.load(std::memory_order_acquire);
    const uint32_t first = s_expectSeq;
    s_expectBlink = 100;
    for (uint32_t i = 0; i < BURST; i++)
        setBlink(amp::Command{ first + i, 100, DWT->CYCCNT });
    for (int i = 0; i < 50 && s_replies.load(std::memory_order_acquire) - before < BURST; i++)
        vTaskDelay(pdMS_TO_TICKS(2));
    const uint32_t burstReplies = s_replies.load(std::memory_order_acquire) - before;   // s_last is current
    printf("  -> burst of %lu calls, %lu answered in order; ring full %lu times\n",
           static_cast<unsigned long>(BURST), static_cast<unsigned long>(burstReplies),
           static_cast<unsigned long>(s_transport.GetSendFullCount()));
    if (burstReplies != BURST || s_badReplies != 0 || s_transport.GetSendFullCount() != 0) {
        printf("  [Error] the burst lost or reordered calls\n");
        status = 5;
    }

    printf("  -> the Cortex-M4 ran %lu commands (up %lu ms); LD2 blinks every %lu ms; %lu doorbells here\n",
           static_cast<unsigned long>(s_last.commandsRun), static_cast<unsigned long>(s_last.m4UptimeMs),
           static_cast<unsigned long>(s_last.blinkMs), static_cast<unsigned long>(s_signal.GetWakeCount()));
    const uint32_t m4SendErrors = amp::GetShared().m4SendErrors;
    if (m4SendErrors != 0) {
        printf("  [Error] the Cortex-M4 failed to send %lu answers\n",
               static_cast<unsigned long>(m4SendErrors));
        status = 5;
    }
    if (s_remoteErrors != 0 || PrintM4Fault())
        status = 5;

    printf(status == 0 ? "  -> AMP LINK PASSED\n" : "  -> AMP LINK FAILED\n");
    return status;
}

// HSEM doorbell interrupt forwarding (CM7 uses HSEM1_IRQHandler)
extern "C" void HAL_HSEM_FreeCallback(uint32_t SemMask) { s_signal.OnFreeFromIsr(SemMask); }
extern "C" void HSEM1_IRQHandler(void) { HAL_HSEM_IRQHandler(); }
