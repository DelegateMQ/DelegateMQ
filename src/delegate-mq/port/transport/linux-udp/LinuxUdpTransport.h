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
/// 3. **Non-Blocking I/O**: Configures socket receive timeouts (`SO_RCVTIMEO`) to 
///    prevent indefinite blocking during polling loops.
/// 4. **Address Management**: Automatically updates the target address on the receiver 
///    side to support reliable bidirectional ACKs.
/// 
/// @note This class is specific to Linux and uses POSIX socket APIs.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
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
    /// SetRecvTimeout() with a short timeout after Create().
    int Create(Type type, const char* addr, uint16_t port)
    {
        Close();    // a second Create() replaces the socket instead of leaking it

        const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        m_closing.store(false, std::memory_order_release);
        m_type = type;

        // Create UDP socket
        m_socket = socket(AF_INET, SOCK_DGRAM, 0);
        if (m_socket < 0)
        {
            DMQ_LOG_ERR("LinuxUdpTransport", "socket creation failed: %s", strerror(errno));
            return -1;
        }

        int opt = 1;
        setsockopt(m_socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#ifdef SO_REUSEPORT
        setsockopt(m_socket, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif

        memset(&m_addr, 0, sizeof(m_addr));
        m_addr.sin_family = AF_INET;
        m_addr.sin_port = htons(port);

        if (type == Type::PUB)
        {
            if (addr == nullptr || inet_aton(addr, &m_addr.sin_addr) == 0)
            {
                DMQ_LOG_ERR("LinuxUdpTransport", "invalid IP address format: %s", addr ? addr : "");
                Close();
                return -1;
            }

            // A short timeout (DMQ_UDP_PUB_RECV_TIMEOUT_MS) so polling for ACKs
            // doesn't hold up the sender
            const uint32_t pubMs = static_cast<uint32_t>(dmq::UDP_PUB_RECV_TIMEOUT.count());
            m_recvTimeoutMs.store(pubMs, std::memory_order_relaxed);
            struct timeval timeout = ToTimeval(dmq::UDP_PUB_RECV_TIMEOUT);

            if (setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
            {
                DMQ_LOG_ERR("LinuxUdpTransport", "setsockopt(SO_RCVTIMEO) failed: %s", strerror(errno));
                Close();
                return -1;
            }
        }
        else if (type == Type::SUB)
        {
            if (addr == nullptr || addr[0] == '\0' || inet_aton(addr, &m_addr.sin_addr) == 0)
            {
                m_addr.sin_addr.s_addr = INADDR_ANY;
            }

            if (bind(m_socket, reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr)) < 0)
            {
                DMQ_LOG_ERR("LinuxUdpTransport", "bind failed: %s", strerror(errno));
                Close();
                return -1;
            }

            // DMQ_UDP_SUB_RECV_TIMEOUT_MS: Receive() returns RECEIVE_NO_DATA after
            // it, so the receiving thread can check for exit
            const uint32_t subMs = static_cast<uint32_t>(dmq::UDP_SUB_RECV_TIMEOUT.count());
            m_recvTimeoutMs.store(subMs, std::memory_order_relaxed);
            struct timeval timeout = ToTimeval(dmq::UDP_SUB_RECV_TIMEOUT);

            if (setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
            {
                DMQ_LOG_ERR("LinuxUdpTransport", "setsockopt(SO_RCVTIMEO) failed: %s", strerror(errno));
                Close();
                return -1;
            }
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
        if (m_socket != -1)
        {
            shutdown(m_socket, SHUT_RDWR);
            close(m_socket);
            m_socket = -1;
        }
    }

    /// @brief Change how long Receive() waits for a datagram.
    /// @note 0 waits indefinitely (matching SO_RCVTIMEO and Win32UdpTransport).
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const auto raw = timeout.count();
        const uint32_t ms = raw <= 0 ? 0u : (raw > 0x7FFFFFFFLL ? 0x7FFFFFFFu : static_cast<uint32_t>(raw));
        m_recvTimeoutMs.store(ms, std::memory_order_relaxed);
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_socket != -1)
        {
            struct timeval tv = ToTimeval(std::chrono::milliseconds(ms));
            setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (os.fail()) {
            DMQ_LOG_ERR("LinuxUdpTransport", "ByteWriter is in a failed state");
            return -1;
        }
        if (m_socket == -1) {
            return -1;
        }
        // Allow ACKs on SUB sockets. Block only regular data.
        if (m_type == Type::SUB && header.GetId() != dmq::ACK_REMOTE_ID) {
            DMQ_LOG_ERR("LinuxUdpTransport", "cannot send non-ACK on SUB socket");
            return -1;
        }

        if (m_sendTransport != this) {
            DMQ_LOG_ERR("LinuxUdpTransport", "transport is receive-only");
            return -1;
        }

        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            DMQ_LOG_ERR("LinuxUdpTransport", "payload too large for static buffer");
            return -1;
        }
        uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        // Prepare header values in Network Byte Order
        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);
        wireHeader.Encode(m_sendBuffer);

        // Copy payload after header
        if (payloadLen > 0) {
            memcpy(m_sendBuffer + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        size_t totalSize = DmqHeader::HEADER_SIZE + payloadLen;

        ssize_t sent = sendto(m_socket, m_sendBuffer, totalSize, 0,
            reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr));
            
        if (sent != static_cast<ssize_t>(totalSize)) return -1;

        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);   // nothing until a message arrives
        // m_recvMutex, not m_mutex: a Send() on another thread (e.g. a PUB socket
        // that also drains its ACKs here) isn't held up for the receive timeout.
        const std::lock_guard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        if (m_recvTransport != this) {
            DMQ_LOG_ERR("LinuxUdpTransport", "transport is send-only");
            return -1;
        }
        if (m_socket == -1 || m_closing.load(std::memory_order_acquire))
            return -1;

        // Wait for readability in bounded poll() slices so Close() wakes
        // Receive() promptly even when timeout is long or 0 (infinite).
        const uint32_t ms = m_recvTimeoutMs.load(std::memory_order_relaxed);
        const auto deadline = (ms > 0u)
            ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(ms))
            : std::chrono::steady_clock::time_point{};

        for (;;)
        {
            if (m_closing.load(std::memory_order_acquire))
                return -1;

            int sliceMs = POLL_SLICE_MS;
            if (ms > 0u) {
                auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                    return RECEIVE_NO_DATA;
                auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                if (remMs <= 0) remMs = 1;
                sliceMs = (remMs < POLL_SLICE_MS) ? static_cast<int>(remMs) : POLL_SLICE_MS;
            }

            struct pollfd pfd{};
            pfd.fd = m_socket;
            pfd.events = POLLIN;
            const int ready = poll(&pfd, 1, sliceMs);
            if (ready > 0)
                break;
            if (ready < 0) {
                if (errno == EINTR)
                    continue;
                return -1;
            }
        }

        sockaddr_in fromAddr{};
        socklen_t addrLen = sizeof(fromAddr);
        // MSG_TRUNC: return the datagram's real length, so one larger than the
        // buffer is detected and dropped rather than delivered cut short.
        ssize_t size = recvfrom(m_socket, m_buffer, sizeof(m_buffer), MSG_TRUNC,
            reinterpret_cast<struct sockaddr*>(&fromAddr), &addrLen);

        if (size < 0)
        {
            if (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR)
                return RECEIVE_NO_DATA; // Timeout / interrupted
            return -1;
        }

        if (size < static_cast<ssize_t>(DmqHeader::HEADER_SIZE) ||
            size > static_cast<ssize_t>(sizeof(m_buffer))) {
            return -1;  // runt, or truncated
        }

        // 1. Read Header directly from m_buffer (Network Byte Order)
        header.Decode(m_buffer);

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
            is.assign(m_buffer + DmqHeader::HEADER_SIZE, payloadSize);
        }

        // 3. Handle ACKs and Metadata
        // ACK step (common/TransportAck.h). A SUB socket ACKs straight back to the
        // sender's address (recvfrom()'s)
        if (!HandleAck(header, m_transportMonitor) && m_sendTransport && m_type == Type::SUB)
        {
            char ackBuf[DmqHeader::HEADER_SIZE];
            EncodeAck(header.GetSeqNum(), ackBuf);
            if (sendto(m_socket, ackBuf, DmqHeader::HEADER_SIZE, 0,
                    reinterpret_cast<struct sockaddr*>(&fromAddr), sizeof(fromAddr)) < 0)
                ReportAckFailed(header.GetSeqNum(), errno, "LinuxUdpTransport");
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
    static struct timeval ToTimeval(std::chrono::milliseconds ms)
    {
        struct timeval tv{};
        if (ms.count() > 0) {
            tv.tv_sec = static_cast<time_t>(ms.count() / 1000);
            tv.tv_usec = static_cast<suseconds_t>((ms.count() % 1000) * 1000);
        }
        return tv;
    }
    int m_socket = -1;
    sockaddr_in m_addr{};
    Type m_type = Type::PUB;
    std::atomic<uint32_t> m_recvTimeoutMs{ static_cast<uint32_t>(dmq::UDP_SUB_RECV_TIMEOUT.count()) };
    std::atomic<bool>     m_closing{ false };

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;

    /// @note UDP datagrams larger than the network MTU (typically 1500 bytes) will be 
    /// fragmented by the IP layer. If any fragment is lost, the entire message is 
    /// discarded. For maximum reliability, keep serialized messages under 1400 bytes.
    /// Messages exceeding BUFFER_SIZE will be truncated and discarded by the OS.
    static constexpr int POLL_SLICE_MS = 20;
    static constexpr size_t BUFFER_SIZE = 4096;
    char m_buffer[BUFFER_SIZE] = { 0 };
    char m_sendBuffer[BUFFER_SIZE] = { 0 };
    dmq::RecursiveMutex m_mutex;        ///< Socket open/close and Send() state
    dmq::RecursiveMutex m_recvMutex;    ///< Held by Receive(); taken before m_mutex
};

using UdpTransport = LinuxUdpTransport;

} // namespace dmq::transport

#endif // LINUX_UDP_TRANSPORT_H