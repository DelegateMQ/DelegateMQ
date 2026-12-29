/// @file main.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief C++ server for DelegateMQ cross-language interop demonstration.
///
/// @details This application sends sensor data to and receives commands
/// from C# and Python clients using the DelegateMQ DataBus.
///
/// Usage: InteropServer [seconds]. With no argument it runs until Ctrl+C.

#include "delegate-mq/extras/databus/DataBus.h"
#include "delegate-mq/port/serialize/msgpack/MsgpackSerializer.h"
#include "delegate-mq/extras/util/NetworkConnect.h"
#include "delegate-mq/extras/util/Error.h"
#include <iostream>
#include <thread>
#include <chrono>
#include <atomic>
#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <mutex>
#include <vector>

// SensorData is published over multicast so the C# and Python clients can both
// receive it concurrently; Command stays unicast since the server is its only recipient.
// Each client sends commands to its own port, received by its own Participant, so
// each client's sequence numbers are checked for duplicates apart from the other's.
#ifdef _WIN32
#include "delegate-mq/port/transport/win32-udp/Win32UdpTransport.h"
#include "delegate-mq/port/transport/win32-udp/MulticastTransport.h"
using CommandTransportType = dmq::transport::Win32UdpTransport;
#else
#include "delegate-mq/port/transport/linux-udp/LinuxUdpTransport.h"
#include "delegate-mq/port/transport/linux-udp/MulticastTransport.h"
using CommandTransportType = dmq::transport::LinuxUdpTransport;
#endif
using SensorDataTransportType = dmq::transport::MulticastTransport;

// Must match the C# and Python clients.
static const char* MULTICAST_GROUP = "239.1.1.50";

using namespace dmq::databus;
using namespace dmq::transport;

// 1. Define Data Structures (Must match C# and Python)
struct SensorData {
    int id;
    float value;
    MSGPACK_DEFINE(id, value);
};

struct Command {
    int pollingRateMs;
    MSGPACK_DEFINE(pollingRateMs);
};

// 2. Define Remote IDs (Must match C# and Python)
enum RemoteId : dmq::DelegateRemoteId {
    SensorDataId = 100,
    CommandId = 101
};

// A command's polling rate is clamped to this range: it comes from the network
static constexpr int MIN_POLLING_RATE_MS = 50;
static constexpr int MAX_POLLING_RATE_MS = 60000;

static std::atomic<bool> g_running{ true };

// Lines come from the main loop, both receive threads and the error handler
static std::mutex g_printMutex;
template <typename... Args>
static void Print(const Args&... args) {
    std::lock_guard<std::mutex> lock(g_printMutex);
    (std::cout << ... << args) << std::endl;
}

static void OnSignal(int) { g_running = false; }

// Every recoverable error the library reports (a send that failed, a malformed
// frame, a full queue...). Runs on the thread that hit it, outside library locks.
static void OnDmqError(const dmq::ErrorEvent& e) {
    Print("[ERROR] ", dmq::ErrorSourceName(e.source), " code=", e.code, " aux=", e.aux,
          " id=", e.id, " seq=", e.seq, " name=", e.name ? e.name : "");
}

int main(int argc, char* argv[]) {
    const int duration = (argc > 1) ? std::atoi(argv[1]) : 0;   // seconds; 0 = until stopped
    std::signal(SIGINT, OnSignal);
    dmq::SetErrorHandler(&OnDmqError);

    dmq::util::NetworkContext netContext;
    std::cout << "Starting C++ Interop Server..." << std::endl;

    std::string localIP = dmq::util::NetworkContext::GetLocalAddress();

    // 3. Setup Transport (multicast PUB on 8000, unicast SUB on 8001 for C# and 8002 for Python)
    auto pubTransport = std::make_unique<SensorDataTransportType>();
    auto csharpSubTransport = std::make_unique<CommandTransportType>();
    auto pythonSubTransport = std::make_unique<CommandTransportType>();

    if (pubTransport->Create(SensorDataTransportType::Type::PUB, MULTICAST_GROUP, 8000, localIP.c_str()) != 0 ||
        csharpSubTransport->Create(CommandTransportType::Type::SUB, "", 8001) != 0 ||
        pythonSubTransport->Create(CommandTransportType::Type::SUB, "", 8002) != 0) {
        std::cerr << "Failed to create transports" << std::endl;
        return -1;
    }

    // Participants in DelegateMQ currently wrap a single ITransport.
    // We create one for outgoing (Publisher) and one incoming (Subscriber) per client.
    auto pubParticipant = std::make_shared<Participant>(*pubTransport);
    auto csharpSubParticipant = std::make_shared<Participant>(*csharpSubTransport);
    auto pythonSubParticipant = std::make_shared<Participant>(*pythonSubTransport);

    // Only pubParticipant has outgoing topics, so only it is added to the DataBus.
    DataBus::AddParticipant(pubParticipant);

    // 4. Register Serializers
    static dmq::serialization::msgpack::Serializer<void(SensorData)> sensorSer;
    static dmq::serialization::msgpack::Serializer<void(Command)> cmdSer;

    // Outgoing SensorTopic -> SensorDataId (100) on pubParticipant
    DataBus::RegisterSerializer<SensorData>("SensorTopic", sensorSer);
    pubParticipant->AddRemoteTopic("SensorTopic", SensorDataId);

    // 5. Handle Incoming Commands from C#/Python
    static std::atomic<int> pollingRateMs{ 1000 };
    DataBus::AddIncomingTopic<Command>("CommandTopic", CommandId, *csharpSubParticipant, cmdSer);
    DataBus::AddIncomingTopic<Command>("CommandTopic", CommandId, *pythonSubParticipant, cmdSer);

    auto cmdConn = DataBus::Subscribe<Command>("CommandTopic", [](const Command& cmd) {
        const int rate = std::clamp(cmd.pollingRateMs, MIN_POLLING_RATE_MS, MAX_POLLING_RATE_MS);
        Print("[RECV] Command: pollingRateMs=", cmd.pollingRateMs,
              rate != cmd.pollingRateMs ? " (clamped to " + std::to_string(rate) + ")" : "");
        pollingRateMs = rate;
    });

    // DataBus errors, e.g. a client command that fails to deserialize
    // (ERR_DESERIALIZE) because its MessagePack layout doesn't match Command. The
    // receiving participants aren't on the DataBus, so their errors are forwarded
    // to it explicitly.
    auto errConn = DataBus::SubscribeError([](const dmq::xstring& topic, dmq::DelegateError err) {
        Print("[ERROR] DataBus topic=", topic, " error=", static_cast<int>(err));
    });
    auto csharpErrFwd = DataBus::ForwardParticipantErrors(*csharpSubParticipant);
    auto pythonErrFwd = DataBus::ForwardParticipantErrors(*pythonSubParticipant);

    // A retried command the server already applied is dropped, not applied twice.
    // So is the first command of a client restarted within the duplicate window
    // (about 8 s) under the same node ID: it is ACKed but not applied. Print both.
    auto onDuplicate = [](const char* client) {
        return [client](dmq::DelegateRemoteId id, uint16_t seq, uint8_t node) {
            Print("[DUP]  ", client, " id=", id, " seq=", seq, " node=", static_cast<int>(node),
                  " dropped as a duplicate");
        };
    };
    auto csharpDupConn = csharpSubParticipant->OnDuplicateDropped.Connect(dmq::MakeDelegate(onDuplicate("C#")));
    auto pythonDupConn = pythonSubParticipant->OnDuplicateDropped.Connect(dmq::MakeDelegate(onDuplicate("Python")));

    // Start a thread per client to process incoming messages from its subTransport.
    // ProcessIncoming() returns after the transport's receive timeout, so the
    // threads see g_running go false and can be joined.
    std::vector<std::thread> recvThreads;
    for (auto* subParticipant : { csharpSubParticipant.get(), pythonSubParticipant.get() }) {
        recvThreads.emplace_back([subParticipant]() {
            while (g_running) {
                subParticipant->ProcessIncoming();
            }
        });
    }

    // 6. Main Loop: Publish sensor data
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(duration);
    int id = 0;
    while (g_running) {
        SensorData data{ ++id, 25.5f + (float)(id % 10) };
        Print("[SEND] SensorData id=", data.id, " val=", data.value, " (Rate: ", pollingRateMs.load(), "ms)");
        DataBus::Publish<SensorData>("SensorTopic", data);

        // Wait out the polling period in short slices, so Ctrl+C and the end of a
        // timed run take effect at once
        const auto next = std::chrono::steady_clock::now() + std::chrono::milliseconds(pollingRateMs.load());
        while (g_running && std::chrono::steady_clock::now() < next)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (duration > 0 && std::chrono::steady_clock::now() >= deadline)
            g_running = false;
    }

    // Shutdown: stop publishing, then the receivers, then close the transports
    // while every Participant that uses them is still alive.
    pubParticipant->StopSending();
    DataBus::RemoveParticipant(pubParticipant);
    csharpSubParticipant->SetStopping(true);
    pythonSubParticipant->SetStopping(true);
    for (auto& t : recvThreads)
        t.join();
    pubTransport->Close();
    csharpSubTransport->Close();
    pythonSubTransport->Close();
    std::cout << "Server stopped" << std::endl;
    return 0;
}
