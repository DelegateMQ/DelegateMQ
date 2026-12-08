/// @file main.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Board side of the tcp-mcu sample: ArmLwipTcpTransport on an
/// ESP32-S3 over Wi-Fi (ESP-IDF's network stack is lwIP), driven by the PC
/// host (host/main.cpp) with the desktop TCP transport.
///
/// - Raw SERVER on port 9300: echoes ID_ECHO frames, answers ID_STATUS with
///   the connected client count, and on ID_CONNECT_BACK starts a CLIENT-mode
///   transport to the PC (port 9302) that echoes until ID_BYE.
/// - LinkNode<ArmLwipTcpTransport> SERVER on port 9301: "pc/value" in,
///   "mcu/value" (value + 1000) out RELIABLE, and service 501 (x * 5 + 2).
///   Heartbeats every 500 ms; each link state change prints "TCPMCU LINK up"
///   or "TCPMCU LINK down".
///
/// Prints "TCPMCU READY ip=<address>" once both servers listen, then a
/// statistics line every 5 s.

#include "delegate-mq/DelegateMQ.h"
#include "delegate-mq/extras/databus/DataBus.h"
#include "delegate-mq/extras/databus/LinkNode.h"
#include "delegate-mq/extras/databus/ServiceLink.h"
#include "TcpMcuProtocol.h"
#include "Wifi.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"

#include <atomic>
#include <cstdio>
#include <cstring>

using namespace tcp_mcu;
using dmq::transport::ArmLwipTcpTransport;
using dmq::transport::DmqHeader;
using dmq::databus::DataBus;
using dmq::databus::Reliability;
using dmq::databus::RequestResult;
using Link = dmq::databus::LinkNode<ArmLwipTcpTransport>;

namespace {

ArmLwipTcpTransport g_raw;        // raw SERVER (static: ~3 KB of frame buffers)
ArmLwipTcpTransport g_back;       // CLIENT to the PC (connect-back test)
char g_pcAddr[16] = {};
std::atomic<bool> g_backRunning{ false };

std::atomic<uint32_t> g_rawFrames{ 0 };
std::atomic<uint32_t> g_rawEchoes{ 0 };
std::atomic<uint32_t> g_backEchoes{ 0 };
std::atomic<uint32_t> g_linkValues{ 0 };
std::atomic<uint32_t> g_linkRequests{ 0 };
std::atomic<uint32_t> g_deliveryFailed{ 0 };

void SendEcho(ArmLwipTcpTransport& t, const dmq::ByteReader& in, uint16_t seq)
{
    dmq::ByteWriter out;
    if (in.size() > 0) {
        out.write(in.data(), in.size());
    }
    (void)t.Send(out, DmqHeader(ID_ECHO_REPLY, seq));
}

// The board as a CLIENT: connect to the PC, say HELLO, echo until BYE
void ConnectBackTask(void*)
{
    printf("TCPMCU connect-back to %s:%u\n", g_pcAddr, static_cast<unsigned>(PC_PORT));
    if (g_back.Create(ArmLwipTcpTransport::Type::CLIENT, g_pcAddr, PC_PORT) != 0) {
        printf("TCPMCU connect-back FAILED\n");
        g_backRunning.store(false);
        vTaskDelete(nullptr);
        return;
    }
    g_back.SetRecvTimeout(std::chrono::milliseconds(100));

    const char hello[] = "esp32s3";
    dmq::ByteWriter w;
    w.write(hello, sizeof(hello) - 1);
    (void)g_back.Send(w, DmqHeader(ID_HELLO, 1));

    // Ends on BYE, on a lost connection, or after 60 s idle
    int idleTicks = 0;
    while (idleTicks < 600) {
        dmq::ByteReader in;
        DmqHeader hdr;
        const int rc = g_back.Receive(in, hdr);
        if (rc == dmq::transport::ITransport::RECEIVE_NO_DATA) {
            ++idleTicks;
            continue;
        }
        if (rc < 0) {
            break;
        }
        idleTicks = 0;
        if (hdr.GetId() == ID_ECHO) {
            SendEcho(g_back, in, hdr.GetSeqNum());
            g_backEchoes.fetch_add(1);
        } else if (hdr.GetId() == ID_BYE) {
            break;
        }
    }
    g_back.Close();
    printf("TCPMCU connect-back closed (%u echoes)\n", static_cast<unsigned>(g_backEchoes.load()));
    g_backRunning.store(false);
    vTaskDelete(nullptr);
}

void RawServerTask(void*)
{
    if (g_raw.Create(ArmLwipTcpTransport::Type::SERVER, nullptr, RAW_PORT) != 0) {
        printf("TCPMCU FAIL raw server Create()\n");
        vTaskDelete(nullptr);
        return;
    }
    g_raw.SetRecvTimeout(std::chrono::milliseconds(100));

    for (;;) {
        dmq::ByteReader in;
        DmqHeader hdr;
        if (g_raw.Receive(in, hdr) != 0) {
            continue;   // no data, or a client dropped (the transport closed it)
        }
        g_rawFrames.fetch_add(1);
        switch (hdr.GetId()) {
        case ID_ECHO:
            SendEcho(g_raw, in, hdr.GetSeqNum());
            g_rawEchoes.fetch_add(1);
            break;
        case ID_STATUS: {
            const char count = static_cast<char>(g_raw.GetClientCount());
            dmq::ByteWriter w;
            w.write(&count, 1);
            (void)g_raw.Send(w, DmqHeader(ID_STATUS_REPLY, hdr.GetSeqNum()));
            break;
        }
        case ID_CONNECT_BACK:
            if (!g_backRunning.load() && in.size() > 0 && in.size() < sizeof(g_pcAddr)) {
                std::memcpy(g_pcAddr, in.data(), in.size());
                g_pcAddr[in.size()] = '\0';
                g_backRunning.store(true);
                xTaskCreate(ConnectBackTask, "TcpBack", 8192, nullptr, 5, nullptr);
            }
            break;
        default:
            break;  // ACKs of our replies, and anything else
        }
    }
}

void OnDeliveryFailed(const dmq::xstring&, dmq::DelegateRemoteId, uint16_t)
{
    g_deliveryFailed.fetch_add(1);
}

RequestResult<int> Compute(const int& x)
{
    g_linkRequests.fetch_add(1);
    return x * 5 + 2;
}

void OnLinkState(const dmq::xstring& peer, bool up)
{
    printf("TCPMCU LINK %s (%s)\n", up ? "up" : "down", peer.c_str());
}

void OnPcValue(const int& v)
{
    g_linkValues.fetch_add(1);
    DataBus::Publish<int>(MCU_VALUE, v + 1000);
}

} // namespace

extern "C" void app_main(void)
{
    printf("\nTCPMCU: DelegateMQ ArmLwipTcpTransport on ESP32-S3 (lwIP over Wi-Fi)\n");

    if (!sensornode::esp32s3::StartWifi(30000)) {
        printf("TCPMCU FAIL Wi-Fi (set the SSID with pio run -t menuconfig)\n");
        return;
    }

    dmq::Init();

    xTaskCreate(RawServerTask, "TcpRaw", 8192, nullptr, 5, nullptr);

    // LinkNode SERVER: DataBus values and a service over the same TCP link
    static dmq::serialization::Serializer<void(int)> serInt;
    static Link link("Tcp");
    if (link.GetTransport().Create(ArmLwipTcpTransport::Type::SERVER, nullptr, LINK_PORT) != 0) {
        printf("TCPMCU FAIL link server Create()\n");
        return;
    }
    // INTERNAL_BLOCKING below: the receive thread sleeps in Receive() until a
    // frame arrives; the default 100 ms timeout only bounds Stop()
    link.Receive<int>(PC_VALUE, RID_PC_VALUE, serInt);
    link.Send<int>(MCU_VALUE, RID_MCU_VALUE, serInt, Reliability::RELIABLE);
    static auto valueConn = DataBus::Subscribe<int>(PC_VALUE, &OnPcValue);
    static auto failConn = link.OnDeliveryFailed.Connect(dmq::MakeDelegate(&OnDeliveryFailed));
    static auto stateConn = link.OnLinkStateChanged.Connect(dmq::MakeDelegate(&OnLinkState));
    // A silent PC (unplugged, Wi-Fi gone) is noticed within 2 s. A TCP server
    // needs no SetReconnect(): it accepts the PC's next connection on its own.
    link.SetHeartbeat(std::chrono::milliseconds(500), std::chrono::milliseconds(2000));
    link.Services().AddService<int, int>(SERVICE_ID, serInt, serInt);
    link.Services().Serve<int, int>(SERVICE_ID, dmq::MakeDelegate(&Compute));
    if (!link.Start("PC", Link::RecvMode::INTERNAL_BLOCKING)) {
        printf("TCPMCU FAIL LinkNode Start()\n");
        return;
    }

    printf("TCPMCU READY ip=%s raw=%u link=%u\n", sensornode::esp32s3::WifiAddress(),
           static_cast<unsigned>(RAW_PORT), static_cast<unsigned>(LINK_PORT));

    // This task runs DelegateMQ's timers (LinkNode's retry and receive ticks)
    TickType_t lastStats = xTaskGetTickCount();
    for (;;) {
        dmq::util::Timer::ProcessTimers();
        vTaskDelay(pdMS_TO_TICKS(2));
        if (xTaskGetTickCount() - lastStats >= pdMS_TO_TICKS(5000)) {
            lastStats = xTaskGetTickCount();
            printf("TCPMCU STATS rawClients=%u rawFrames=%u rawEchoes=%u backEchoes=%u "
                   "linkValues=%u linkRequests=%u deliveryFailed=%u freeHeap=%u minFreeHeap=%u\n",
                   static_cast<unsigned>(g_raw.GetClientCount()),
                   static_cast<unsigned>(g_rawFrames.load()),
                   static_cast<unsigned>(g_rawEchoes.load()),
                   static_cast<unsigned>(g_backEchoes.load()),
                   static_cast<unsigned>(g_linkValues.load()),
                   static_cast<unsigned>(g_linkRequests.load()),
                   static_cast<unsigned>(g_deliveryFailed.load()),
                   static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                   static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)));
        }
    }
}
