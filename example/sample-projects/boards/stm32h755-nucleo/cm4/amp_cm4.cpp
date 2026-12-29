/// @file amp_cm4.cpp
/// NUCLEO-H755ZI-Q, Cortex-M4: FreeRTOS and side B of the link to the
/// Cortex-M7 (amp.h).
///
/// Two tasks: the link task attaches once the M7 opens side A, then receives
/// SetBlink(Command) calls and answers each with Telemetry; the blink task
/// toggles LD2 (yellow) at the period the last command set. The same code as
/// side B of the desktop sample transport/shm-ring.

#include "amp.h"
#include "delegate-mq/port/transport/shm-ring/Stm32HsemSignal.h"
#include "stm32h7xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include <cstring>

using namespace dmq;
namespace raw = dmq::serialization::raw;

namespace {

raw::Serializer<void(amp::Command)> s_commandSer;
raw::Serializer<void(amp::Telemetry)> s_telemetrySer;

dmq::transport::Stm32HsemSignal s_signal(amp::HSEM_DOORBELL_M4, amp::HSEM_DOORBELL_M7);
amp::Transport s_transport;
RemoteChannel<void(amp::Telemetry)>* s_telemetry = nullptr;

volatile uint32_t s_blinkMs = 500;
uint32_t s_commandsRun = 0;

void SetBlink(amp::Command cmd)
{
    // Runs on the link task; answer at once
    s_blinkMs = cmd.blinkMs;
    s_commandsRun++;
    (*s_telemetry)(amp::Telemetry{ cmd.seq, cmd.blinkMs, s_commandsRun,
                                   static_cast<uint32_t>(xTaskGetTickCount()), cmd.sentCycles });
}

// A Telemetry send failed (runs on the link task, which sends). No console
// here: count it in SRAM4, where the M7 reads it after its test.
void OnTelemetryError(DelegateRemoteId, DelegateError err, DelegateErrorAux)
{
    if (err != DelegateError::SUCCESS) {
        amp::Shared& shared = amp::GetShared();
        shared.m4SendErrors = shared.m4SendErrors + 1;
    }
}

void LinkTask(void*)
{
    RemoteChannel<void(amp::Telemetry)> telemetry(s_transport, s_telemetrySer, amp::TELEMETRY_ID);
    telemetry.SetErrorHandler(MakeDelegate(&OnTelemetryError));
    s_telemetry = &telemetry;

    DelegateFreeRemote<void(amp::Command)> setBlink(&SetBlink, amp::SET_BLINK_ID);
    setBlink.SetSerializer(&s_commandSer);

    // The M7 opens side A once its scheduler runs; until then the block
    // isn't initialized and Create() fails
    s_signal.Start();
    while (s_transport.Create(amp::GetShared().block, amp::Transport::Side::B, &s_signal) != 0)
        vTaskDelay(pdMS_TO_TICKS(10));
    s_transport.SetSendTransport(nullptr);     // no ACKs: no TransportMonitor on this link

    for (;;) {
        dmq::transport::DmqHeader header;
        ByteReader is;
        if (s_transport.Receive(is, header) == 0 && header.GetId() == amp::SET_BLINK_ID)
            setBlink.Invoke(is);
    }
}

void InitLed()
{
    __HAL_RCC_GPIOE_CLK_ENABLE();
    GPIO_InitTypeDef g = {};
    g.Pin = GPIO_PIN_1;     // LD2, yellow
    g.Mode = GPIO_MODE_OUTPUT_PP;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOE, &g);
}

void BlinkTask(void*)
{
    for (;;) {
        HAL_GPIO_TogglePin(GPIOE, GPIO_PIN_1);
        vTaskDelay(pdMS_TO_TICKS(s_blinkMs));
    }
}

} // namespace

/// Record a fault where the M7 looks for it (amp::Shared::m4Fault), then
/// blink LD2 fast. This core has no console.
extern "C" [[noreturn]] void M4RecordFault(const char* file, unsigned line)
{
    __disable_irq();
    // A fault while recording one (amp::GetShared() itself asserts): stop
    static volatile bool s_faulting = false;
    if (s_faulting)
        for (;;) {}
    s_faulting = true;

    amp::M4Fault& f = amp::GetShared().m4Fault;
    const size_t n = file ? strnlen(file, sizeof f.file - 1) : 0;
    if (n > 0)
        memcpy(f.file, file, n);
    f.file[n] = '\0';
    f.line = line;
    __DSB();
    f.magic = amp::M4Fault::FAULT_MAGIC;
    __DSB();
    InitLed();      // the fault may come before AmpM4Main() set it up
    for (;;) {
        HAL_GPIO_TogglePin(GPIOE, GPIO_PIN_1);
        for (volatile uint32_t i = 0; i < 2000000; i++) {}
    }
}

extern "C" DMQ_NORETURN void FaultHandler(const char* file, unsigned short line)
{
    M4RecordFault(file, line);
}

namespace dmq::util {
    DMQ_NORETURN void FaultHandler(const char* file, unsigned short line)
    {
        M4RecordFault(file, line);
    }
}

// HSEM doorbell interrupt forwarding (CM4 uses HSEM2_IRQHandler)
extern "C" void HAL_HSEM_FreeCallback(uint32_t SemMask) { s_signal.OnFreeFromIsr(SemMask); }
extern "C" void HSEM2_IRQHandler(void) { HAL_HSEM_IRQHandler(); }

extern "C" void AmpM4Main(void)
{
    InitLed();
    dmq::Init();
    if (xTaskCreate(LinkTask, "AmpLink", 1024, nullptr, 3, nullptr) != pdPASS)
        M4RecordFault(__FILE__, __LINE__);
    if (xTaskCreate(BlinkTask, "Blink", 256, nullptr, 1, nullptr) != pdPASS)
        M4RecordFault(__FILE__, __LINE__);
    vTaskStartScheduler();
    M4RecordFault("vTaskStartScheduler() returned", 0);
}
