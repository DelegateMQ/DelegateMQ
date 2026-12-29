/// @file McuTcpZephyrTests.cpp
/// @brief Zero-hardware unit tests for ZephyrTcpTransport using an in-memory
/// Zephyr zsock_* simulator (mocks/zephyr/zephyr/net/socket.h).
///
/// Covers:
/// - ITransport & LinkNode transport API compatibility
/// - SERVER <-> CLIENT bidirectional framing & targeted ACKs
/// - Fragmented 1-byte reads and 2-byte short writes
/// - Multi-client SERVER cap & clean disconnect handling
/// - Close() interrupting a blocked Receive() promptly

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/extras/util/Fault.h"
#include "delegate-mq/port/transport/zephyr-tcp/ZephyrTcpTransport.h"

#include <memory>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <type_traits>
#include <vector>

using namespace dmq;
using namespace dmq::transport;
using namespace std::chrono_literals;

namespace {

struct CountingMonitor : public ITransportMonitor {
    std::atomic<int> removedCount{ 0 };
    std::atomic<uint16_t> lastSeq{ 0 };
    bool Add(uint16_t, DelegateRemoteId) override { return true; }
    void Remove(uint16_t seqNum) override {
        lastSeq.store(seqNum, std::memory_order_relaxed);
        removedCount.fetch_add(1, std::memory_order_relaxed);
    }
};

template <typename T, typename = void>
struct HasLinkNodeApi : std::false_type {};
template <typename T>
struct HasLinkNodeApi<T, std::void_t<
    decltype(std::declval<T&>().SetTransportMonitor(static_cast<ITransportMonitor*>(nullptr))),
    decltype(std::declval<T&>().Close())>> : std::true_type {};

static_assert(std::is_base_of<ITransport, ZephyrTcpTransport>::value,
              "ZephyrTcpTransport must derive from ITransport");
static_assert(HasLinkNodeApi<ZephyrTcpTransport>::value,
              "ZephyrTcpTransport must satisfy LinkNode transport API");

void TestZephyrRoundTripFragmentedAndAck()
{
    dmq_tcp_sim::Simulator::Instance().Reset();
    dmq_tcp_sim::Simulator::Instance().SetChunkLimits(2, 1);

    auto serverHeap = std::make_unique<ZephyrTcpTransport>(); ZephyrTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<ZephyrTcpTransport>(); ZephyrTcpTransport& client = *clientHeap;
    CountingMonitor mon;
    client.SetTransportMonitor(&mon);

    DMQ_ASSERT_TRUE(client.Create(ZephyrTcpTransport::Type::CLIENT, "not-an-ip", 6000) == -1);
    DMQ_ASSERT_TRUE(server.Create(ZephyrTcpTransport::Type::SERVER, nullptr, 6000) == 0);
    DMQ_ASSERT_TRUE(client.Create(ZephyrTcpTransport::Type::CLIENT, "127.0.0.1", 6000) == 0);
    server.SetRecvTimeout(50ms);
    client.SetRecvTimeout(50ms);

    ByteWriter out;
    const char payload[] = "Hello Zephyr zsock TCP!";
    out.write(payload, sizeof(payload));
    DMQ_ASSERT_TRUE(client.Send(out, DmqHeader(12, 34)) == 0);

    ByteReader in;
    DmqHeader hdr;
    int rc = server.Receive(in, hdr);
    if (rc == ITransport::RECEIVE_NO_DATA) {
        rc = server.Receive(in, hdr);
    }
    DMQ_ASSERT_TRUE(rc == 0);
    DMQ_ASSERT_TRUE(hdr.GetId() == 12);
    DMQ_ASSERT_TRUE(hdr.GetSeqNum() == 34);
    DMQ_ASSERT_TRUE(in.size() == sizeof(payload));
    DMQ_ASSERT_TRUE(std::memcmp(in.data(), payload, sizeof(payload)) == 0);

    // Verify ACK returned and cleared monitor
    ByteReader ackIn;
    DmqHeader ackHdr;
    DMQ_ASSERT_TRUE(client.Receive(ackIn, ackHdr) == 0);
    DMQ_ASSERT_TRUE(ackHdr.GetId() == dmq::ACK_REMOTE_ID);
    DMQ_ASSERT_TRUE(mon.removedCount.load() == 1);
    DMQ_ASSERT_TRUE(mon.lastSeq.load() == 34);

    // Server -> Client broadcast
    ByteWriter srvOut;
    const char rep[] = "zephyr-server-reply";
    srvOut.write(rep, sizeof(rep));
    DMQ_ASSERT_TRUE(server.Send(srvOut, DmqHeader(13, 35)) == 0);

    ByteReader repIn;
    DmqHeader repHdr;
    DMQ_ASSERT_TRUE(client.Receive(repIn, repHdr) == 0);
    DMQ_ASSERT_TRUE(repHdr.GetId() == 13);
    DMQ_ASSERT_TRUE(repIn.size() == sizeof(rep));
    DMQ_ASSERT_TRUE(std::memcmp(repIn.data(), rep, sizeof(rep)) == 0);

    client.Close();
    server.Close();
}

void TestZephyrCloseUnblocksReceive()
{
    dmq_tcp_sim::Simulator::Instance().Reset();

    auto serverHeap = std::make_unique<ZephyrTcpTransport>(); ZephyrTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<ZephyrTcpTransport>(); ZephyrTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(server.Create(ZephyrTcpTransport::Type::SERVER, "127.0.0.1", 6001) == 0);
    DMQ_ASSERT_TRUE(client.Create(ZephyrTcpTransport::Type::CLIENT, "127.0.0.1", 6001) == 0);
    client.SetRecvTimeout(2000ms);

    std::atomic<int> rc{ 99 };
    std::thread rx([&]() {
        ByteReader in;
        DmqHeader h;
        rc.store(client.Receive(in, h));
    });

    std::this_thread::sleep_for(25ms);
    const auto t0 = std::chrono::steady_clock::now();
    client.Close();
    rx.join();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    DMQ_ASSERT_TRUE(rc.load() == -1);
    DMQ_ASSERT_TRUE(elapsed < 500);

    server.Close();
}

// Regression (found with ArmLwipTcpTransport on an ESP32-S3 over Wi-Fi): a
// frame that pauses part way for longer than the receive timeout, but within
// DMQ_TCP_FRAME_TIMEOUT_MS, must still arrive instead of dropping the link.
void TestZephyrMidFrameStallWithinFrameTimeout()
{
    dmq_tcp_sim::Simulator::Instance().Reset();

    auto serverHeap = std::make_unique<ZephyrTcpTransport>(); ZephyrTcpTransport& server = *serverHeap;
    DMQ_ASSERT_TRUE(server.Create(ZephyrTcpTransport::Type::SERVER, "127.0.0.1", 6002) == 0);
    server.SetRecvTimeout(20ms);

    int fd = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(6002);
    DMQ_ASSERT_TRUE(zsock_inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr) == 1);
    DMQ_ASSERT_TRUE(zsock_connect(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) == 0);

    char frame[DmqHeader::HEADER_SIZE + 64];
    DmqHeader h(91, 3);
    h.SetLength(64);
    h.Encode(frame);
    for (size_t i = 0; i < 64; ++i) frame[DmqHeader::HEADER_SIZE + i] = static_cast<char>(0xC0 + i);

    std::thread writer([&]() {
        (void)zsock_send(fd, frame, 6, 0);    // part of the header
        std::this_thread::sleep_for(150ms);   // > receive timeout, < frame timeout
        (void)zsock_send(fd, frame + 6, sizeof(frame) - 6, 0);
    });

    ByteReader in;
    DmqHeader rh;
    int rc = ITransport::RECEIVE_NO_DATA;
    const auto end = std::chrono::steady_clock::now() + 2s;
    while (rc == ITransport::RECEIVE_NO_DATA && std::chrono::steady_clock::now() < end) {
        rc = server.Receive(in, rh);
    }
    writer.join();

    DMQ_ASSERT_TRUE(rc == 0);
    DMQ_ASSERT_TRUE(rh.GetId() == 91 && rh.GetSeqNum() == 3);
    DMQ_ASSERT_TRUE(in.size() == 64);
    DMQ_ASSERT_TRUE(std::memcmp(in.data(), frame + DmqHeader::HEADER_SIZE, 64) == 0);
    DMQ_ASSERT_TRUE(server.GetClientCount() == 1u);

    (void)zsock_close(fd);
    server.Close();
}

// Review finding: with Zephyr's default CONFIG_ZVFS_OPEN_MAX (4) and
// DMQ_TCP_MAX_CLIENTS (4), accept() fails with ENFILE and leaves the
// connection queued. The server must back off, not spin at 100% CPU.
void TestZephyrAcceptFailureBacksOff()
{
    auto& sim = dmq_tcp_sim::Simulator::Instance();
    sim.Reset();

    auto serverHeap = std::make_unique<ZephyrTcpTransport>(); ZephyrTcpTransport& server = *serverHeap;
    auto clientHeap = std::make_unique<ZephyrTcpTransport>(); ZephyrTcpTransport& client = *clientHeap;
    DMQ_ASSERT_TRUE(server.Create(ZephyrTcpTransport::Type::SERVER, "127.0.0.1", 6010) == 0);
    DMQ_ASSERT_TRUE(client.Create(ZephyrTcpTransport::Type::CLIENT, "127.0.0.1", 6010) == 0);

    sim.SetAcceptError(ENFILE);
    server.SetRecvTimeout(300ms);
    const int calls0 = sim.GetAcceptCalls();
    ByteReader in;
    DmqHeader h;
    DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    const int calls = sim.GetAcceptCalls() - calls0;
    DMQ_ASSERT_TRUE(calls >= 1 && calls <= 5);
    DMQ_ASSERT_TRUE(server.GetAcceptFailureCount() >= 1u);

    sim.SetAcceptError(0);
    DMQ_ASSERT_TRUE(server.Receive(in, h) == ITransport::RECEIVE_NO_DATA);
    DMQ_ASSERT_TRUE(server.GetClientCount() == 1u);

    client.Close();
    server.Close();
}

} // namespace

void McuTcpZephyrTests()
{
    TestZephyrRoundTripFragmentedAndAck();
    TestZephyrCloseUnblocksReceive();
    TestZephyrMidFrameStallWithinFrameTimeout();
    TestZephyrAcceptFailureBacksOff();
}
