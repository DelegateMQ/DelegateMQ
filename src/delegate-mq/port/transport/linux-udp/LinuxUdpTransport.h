#ifndef LINUX_UDP_TRANSPORT_H
#define LINUX_UDP_TRANSPORT_H

/// @file LinuxUdpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
/// 
/// @brief Linux UDP transport implementation for DelegateMQ.
/// 
/// @details
/// This class implements the ITransport interface using standard Linux BSD sockets
/// for connectionless UDP communication. It supports both PUB (Publisher/Sender)
/// and SUB (Subscriber/Receiver) modes.
/// 
/// Key Features:
/// 1. **Direct Execution**: Executes socket operations directly on the calling thread, 
///    relying on OS-level thread safety to avoid deadlocks.
/// 2. **Reliability Support**: Integrates with `TransportMonitor` to track outgoing 
///    sequence numbers and process incoming ACKs to detect packet loss.
/// 3. **Bounded waits**: Receive() polls in short slices up to the receive
///    timeout (0 = check once without waiting), so Close() wakes it promptly.
/// 4. **Address Management**: Automatically updates the target address on the receiver 
///    side to support reliable bidirectional ACKs.
/// 
/// @note This class is specific to Linux and uses POSIX socket APIs.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/DeferredLog.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <poll.h>
#include <fcntl.h>
#include <errno.h>
#include <mutex>
#include <thread>
#include <vector>

namespace dmq::transport {

// Linux UDP transport example
class LinuxUdpTransport : public ITransport
{
    XALLOCATOR
public:
    enum class Type
    {
        PUB,
        SUB
    };

    LinuxUdpTransport() : m_sendTransport(this), m_recvTransport(this)
    {
    }

    ~LinuxUdpTransport()
    {
        Close();
    }

    LinuxUdpTransport(const LinuxUdpTransport&) = delete;
    LinuxUdpTransport& operator=(const LinuxUdpTransport&) = delete;

    /// @brief Open the socket. PUB sends to addr:port (and drains ACKs); SUB binds
    /// port and receives.
    /// @note Receive() blocks up to the receive timeout when nothing arrives:
    /// DMQ_UDP_PUB_RECV_TIMEOUT_MS (2 ms) for PUB, DMQ_UDP_SUB_RECV_TIMEOUT_MS (2 s)
    /// for SUB. A thread that polls a SUB socket between other work (a timer, a
    /// loop that also drains ACKs) stalls for the full 2 s each idle poll: call
    /// SetRecvTimeout() with a short timeout after Create(), or 0 to poll.
    /// @param addr PUB: the destination. SUB: the local address to bind;
    /// nullptr or "" for every interface (one that doesn't parse fails).
    int Create(Type type, const char* addr, uint16_t port)
    {
        DeferredLog<> log("LinuxUdpTransport");   // first: logs and reports after the locks are released
        m_closing.store(true, std::memory_order_release);   // wakes a Receive() in progress
        const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        Close();    // a second Create() replaces the socket instead of leaking it
        m_closing.store(false, std::memory_order_release);
        m_sendOnlyLatched = false;
        m_type = type;

        // Create UDP socket
        m_socket = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (m_socket < 0)
        {
            log.Err("socket creation failed: %s", strerror(errno));
            return -1;
        }

        // Best effort: without them a second socket can't bind the port
        int opt = 1;
        if (setsockopt(m_socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0)
            log.Wrn("SO_REUSEADDR refused: %s", strerror(errno));
#ifdef SO_REUSEPORT
        if (setsockopt(m_socket, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) < 0)
            log.Wrn("SO_REUSEPORT refused: %s", strerror(errno));
#endif

        memset(&m_addr, 0, sizeof(m_addr));
        m_addr.sin_family = AF_INET;
        m_addr.sin_port = htons(port);

        if (type == Type::PUB)
        {
            if (addr == nullptr || inet_aton(addr, &m_addr.sin_addr) == 0)
            {
                log.Err("invalid IP address format: %s", addr ? addr : "");
                CloseLocked();
                return -1;
            }

            // A short timeout (DMQ_UDP_PUB_RECV_TIMEOUT_MS) so polling for ACKs
            // doesn't hold up the sender
            SetRecvTimeout(dmq::UDP_PUB_RECV_TIMEOUT);
        }
        else if (type == Type::SUB)
        {
            // nullptr or "": every interface. An address that doesn't parse
            // fails, rather than quietly binding every interface.
            if (addr == nullptr || addr[0] == '\0')
            {
                m_addr.sin_addr.s_addr = INADDR_ANY;
            }
            else if (inet_aton(addr, &m_addr.sin_addr) == 0)
            {
                log.Err("invalid IP address format: %s", addr);
                CloseLocked();
                return -1;
            }

            if (bind(m_socket, reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr)) < 0)
            {
                log.Err("bind failed: %s", strerror(errno));
                CloseLocked();
                return -1;
            }

            // DMQ_UDP_SUB_RECV_TIMEOUT_MS: Receive() returns RECEIVE_NO_DATA after
            // it, so the receiving thread can check for exit
            SetRecvTimeout(dmq::UDP_SUB_RECV_TIMEOUT);
        }

        return 0;
    }

    /// @details Signals any blocked Receive() to wake up promptly and waits for
    /// it to exit before closing the socket.
    void Close()
    {
        m_closing.store(true, std::memory_order_release);
        const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        CloseLocked();
    }

    /// @brief Change how long Receive() waits for a datagram.
    /// @note 0 checks once without waiting (it used to wait indefinitely).
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const auto raw = timeout.count();
        const uint32_t ms = raw <= 0 ? 0u : (raw > 0x7FFFFFFFLL ? 0x7FFFFFFFu : static_cast<uint32_t>(raw));
        m_recvTimeoutMs.store(ms, std::memory_order_relaxed);
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        DeferredLog<> log("LinuxUdpTransport");   // first: logs and reports after the locks are released
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (os.fail()) {
            log.Err("ByteWriter is in a failed state");
            return -1;
        }
        if (m_socket == -1) {
            return -1;
        }
        // Allow ACKs on SUB sockets. Block only regular data.
        if (m_type == Type::SUB && header.GetId() != dmq::ACK_REMOTE_ID) {
            log.Err("cannot send non-ACK on SUB socket");
            return -1;
        }

        if (m_sendTransport != this) {
            log.Err("transport is receive-only");
            return -1;
        }

        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            log.Err("payload too large for static buffer");
            return -1;
        }
        uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        // Prepare header values in Network Byte Order
        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);
        wireHeader.Encode(m_sendBuffer.data());

        // Copy payload after header
        if (payloadLen > 0) {
            memcpy(m_sendBuffer.data() + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        size_t totalSize = DmqHeader::HEADER_SIZE + payloadLen;

        ssize_t sent = sendto(m_socket, m_sendBuffer.data(), totalSize, 0,
            reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr));
            
        if (sent != static_cast<ssize_t>(totalSize)) return -1;

        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        DeferredLog<> log("LinuxUdpTransport");   // first: logs and reports after the locks are released
        is.assign(nullptr, 0);   // nothing until a message arrives
        // m_recvMutex, not m_mutex: a Send() on another thread (e.g. a PUB socket
        // that also drains its ACKs here) isn't held up for the receive timeout.
        std::unique_lock<dmq::RecursiveMutex> recvLock(m_recvMutex);
        if (m_recvTransport != this) {
            // Every call fails: log once, and wait out the timeout so a polling
            // loop can't spin
            if (!m_sendOnlyLatched) {
                m_sendOnlyLatched = true;
                log.Err("Receive() on a send-only transport (another receive transport is set)");
            }
            const auto ms = m_recvTimeoutMs.load(std::memory_order_relaxed);
            WaitOutFor(std::chrono::milliseconds(ms));
            return -1;
        }
        if (m_socket == -1 || m_closing.load(std::memory_order_acquire))
            return -1;

        // Wait for readability in bounded poll() slices, so Close() wakes
        // Receive() promptly even when the timeout is long; 0 checks once
        const uint32_t ms = m_recvTimeoutMs.load(std::memory_order_relaxed);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        for (;;)
        {
            if (m_closing.load(std::memory_order_acquire))
                return -1;
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            const int sliceMs = (left <= 0) ? 0 : (left < POLL_SLICE_MS ? static_cast<int>(left) : POLL_SLICE_MS);
            struct pollfd pfd{};
            pfd.fd = m_socket;
            pfd.events = POLLIN;
            const int ready = poll(&pfd, 1, sliceMs);
            if (ready > 0)
                break;
            if (ready < 0) {
                if (errno == EINTR)
                    continue;
                // Would fail again at once: log the first of a run, and wait
                // out the timeout so a polling loop can't spin
                if (!m_pollErrLatched) {
                    m_pollErrLatched = true;
                    log.Err("poll() failed: %s", strerror(errno));
                }
                WaitUntil(deadline);
                return -1;
            }
            m_pollErrLatched = false;
            if (sliceMs == 0)
                return RECEIVE_NO_DATA;
        }

        sockaddr_in fromAddr{};
        socklen_t addrLen = sizeof(fromAddr);
        // MSG_TRUNC: return the datagram's real length, so one larger than the
        // buffer is detected and dropped rather than delivered cut short.
        ssize_t size = recvfrom(m_socket, m_buffer.data(), m_buffer.size(), MSG_TRUNC | MSG_DONTWAIT,
            reinterpret_cast<struct sockaddr*>(&fromAddr), &addrLen);

        if (size < 0)
        {
            if (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR)
                return RECEIVE_NO_DATA; // Timeout / interrupted
            return -1;
        }

        if (size < static_cast<ssize_t>(DmqHeader::HEADER_SIZE) ||
            size > static_cast<ssize_t>(m_buffer.size())) {
            return -1;  // runt, or truncated
        }

        // 1. Read Header directly from m_buffer (Network Byte Order)
        header.Decode(m_buffer.data());

        if (!header.IsValid())
        {
            return -1;
        }

        // 2. Write payload to provided stream. One datagram is one message, so
        // the header length must match exactly; anything else is malformed and
        // must not be delivered or ACKed.
        uint16_t payloadSize = header.GetLength();
        if (payloadSize != static_cast<size_t>(size) - DmqHeader::HEADER_SIZE)
            return -1;

        // A SUB replies to whoever sent the last valid message.
        if (m_type == Type::SUB)
        {
            const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
            m_addr = fromAddr;
        }

        if (payloadSize > 0) {
            is.assign(m_buffer.data() + DmqHeader::HEADER_SIZE, payloadSize);
        }

        // 3. Handle ACKs and Metadata
        // ACK step (common/TransportAck.h). A SUB socket ACKs straight back to the
        // sender's address (recvfrom()'s)
        if (header.GetId() == dmq::ACK_REMOTE_ID)
        {
            // An ACK (no payload): clear it in the monitor after the lock,
            // whose OnSendStatus subscribers run application code
            ITransportMonitor* const monitor = m_transportMonitor;
            recvLock.unlock();
            (void)HandleAck(header, monitor);   // true: it is an ACK
            return 0;
        }
        if (m_sendTransport && m_type == Type::SUB)
        {
            char ackBuf[DmqHeader::HEADER_SIZE];
            EncodeAck(header.GetSeqNum(), ackBuf);
            if (sendto(m_socket, ackBuf, DmqHeader::HEADER_SIZE, 0,
                    reinterpret_cast<struct sockaddr*>(&fromAddr), sizeof(fromAddr)) < 0)
                log.AckFailed(header.GetSeqNum(), errno);
        }

        return 0;
    }

    void SetTransportMonitor(ITransportMonitor* transportMonitor)
    {
        m_transportMonitor = transportMonitor;
    }

    void SetSendTransport(ITransport* sendTransport)
    {
        m_sendTransport = sendTransport;
    }

    void SetRecvTransport(ITransport* recvTransport)
    {
        m_recvTransport = recvTransport;
    }

private:
    int m_socket = -1;
    sockaddr_in m_addr{};
    Type m_type = Type::PUB;
    bool m_pollErrLatched = false;     ///< A failing poll() run was logged (m_recvMutex)
    bool m_sendOnlyLatched = false;     ///< "send-only" was logged (m_recvMutex)
    std::atomic<uint32_t> m_recvTimeoutMs{ static_cast<uint32_t>(dmq::UDP_SUB_RECV_TIMEOUT.count()) };
    std::atomic<bool>     m_closing{ false };

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;

    /// @note UDP datagrams larger than the network MTU (typically 1500 bytes) will be 
    /// fragmented by the IP layer. If any fragment is lost, the entire message is 
    /// discarded. For maximum reliability, keep serialized messages under 1400 bytes.
    /// A datagram larger than BUFFER_SIZE is dropped (Receive() returns -1).
    static constexpr int POLL_SLICE_MS = 20;
    /// A whole message (DMQ_MAX_MESSAGE_SIZE) plus header, at most the largest UDP payload
    static constexpr size_t BUFFER_SIZE = (dmq::MAX_MESSAGE_SIZE + DmqHeader::HEADER_SIZE < 65507u)
        ? dmq::MAX_MESSAGE_SIZE + DmqHeader::HEADER_SIZE : 65507u;
    std::vector<char> m_buffer = std::vector<char>(BUFFER_SIZE);       // heap: desktop only
    std::vector<char> m_sendBuffer = std::vector<char>(BUFFER_SIZE);

    /// Sleep for `dur` in poll slices (Close() cuts it short).
    void WaitOutFor(std::chrono::milliseconds dur)
    {
        WaitUntil(std::chrono::steady_clock::now() + dur);
    }

    /// Sleep until `deadline` in slices of at most POLL_SLICE_MS (Close() cuts it short).
    void WaitUntil(std::chrono::steady_clock::time_point deadline)
    {
        while (!m_closing.load(std::memory_order_acquire)) {
            const auto left = deadline - std::chrono::steady_clock::now();
            if (left <= std::chrono::steady_clock::duration::zero())
                return;
            const auto slice = std::chrono::milliseconds(POLL_SLICE_MS);
            std::this_thread::sleep_for(left < slice ? left : slice);
        }
    }

    void CloseLocked()
    {
        if (m_socket != -1)
        {
            shutdown(m_socket, SHUT_RDWR);
            close(m_socket);
            m_socket = -1;
        }
    }
    dmq::RecursiveMutex m_mutex;        ///< Socket open/close and Send() state
    dmq::RecursiveMutex m_recvMutex;    ///< Held by Receive(); taken before m_mutex
};

using UdpTransport = LinuxUdpTransport;

} // namespace dmq::transport

#endif // LINUX_UDP_TRANSPORT_H