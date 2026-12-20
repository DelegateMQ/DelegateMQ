#ifndef LINUX_MULTICAST_TRANSPORT_H
#define LINUX_MULTICAST_TRANSPORT_H

/// @file MulticastTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Linux multicast UDP transport: PUB sends to a multicast group, SUB joins it.

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/DeferredLog.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <net/if.h>
#include <poll.h>
#include <fcntl.h>
#include <errno.h>

namespace dmq::transport {

/// @brief Linux Multicast UDP transport implementation for DelegateMQ.
/// @details PUB sends to the group (TTL 3, loopback on so a SUB on the same
/// host receives); SUB joins it on `localInterface`. Receive() waits up to the
/// receive timeout (default 1 s, 0 = check once without waiting) in short
/// slices, so Close() from another thread returns promptly.
class MulticastTransport : public ITransport
{
    XALLOCATOR
public:
    enum class Type { PUB, SUB };

    MulticastTransport() = default;
    ~MulticastTransport() { Close(); }

    MulticastTransport(const MulticastTransport&) = delete;
    MulticastTransport& operator=(const MulticastTransport&) = delete;

    /// @return 0 on success, -1 on failure (logged).
    int Create(Type type, const char* groupAddr, uint16_t port, const char* localInterface = "0.0.0.0")
    {
        DeferredLog<> log(NAME);   // first: logs after the locks are released
        m_closing.store(true, std::memory_order_release);   // wakes a Receive() in progress
        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        const std::lock_guard<std::mutex> lock(m_mutex);
        CloseLocked();    // a second Create() replaces the socket instead of leaking it
        m_closing.store(false, std::memory_order_release);
        m_errLatched = false;

        if (groupAddr == nullptr || localInterface == nullptr) {
            log.Err("Create: no group address or interface");
            return -1;
        }

        m_type = type;
        m_socket = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (m_socket < 0) {
            log.Err("socket failed (%d)", errno);
            return -1;
        }

        // Both best effort: without them a second SUB on the port can't bind,
        // or a SUB on this host doesn't hear this PUB
        int reuse = 1;
        if (setsockopt(m_socket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0)
            log.Wrn("SO_REUSEADDR refused (%d)", errno);
        int loop = 1;
        if (setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop)) < 0)
            log.Wrn("IP_MULTICAST_LOOP refused (%d)", errno);

        memset(&m_addr, 0, sizeof(m_addr));
        m_addr.sin_family = AF_INET;
        m_addr.sin_port = htons(port);

        if (type == Type::PUB) {
            struct in_addr interface_addr{};
            if (inet_pton(AF_INET, groupAddr, &m_addr.sin_addr) != 1 ||
                inet_pton(AF_INET, localInterface, &interface_addr) != 1) {
                log.Err("invalid address (group %s, interface %s)", groupAddr, localInterface);
                CloseLocked();
                return -1;
            }
            // The interface matters: without it the group goes out the default route
            if (setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_IF, &interface_addr, sizeof(interface_addr)) < 0) {
                log.Err("IP_MULTICAST_IF %s refused (%d)", localInterface, errno);
                CloseLocked();
                return -1;
            }
            int ttl = TTL;
            if (setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)) < 0)
                log.Wrn("IP_MULTICAST_TTL refused (%d): the system default (1) applies", errno);
        }
        else {
            m_addr.sin_addr.s_addr = INADDR_ANY;
            if (bind(m_socket, reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr)) < 0) {
                log.Err("bind to port %u failed (%d)", static_cast<unsigned>(port), errno);
                CloseLocked();
                return -1;
            }

            struct ip_mreq mreq{};
            if (inet_pton(AF_INET, groupAddr, &mreq.imr_multiaddr) != 1 ||
                inet_pton(AF_INET, localInterface, &mreq.imr_interface) != 1) {
                log.Err("invalid address (group %s, interface %s)", groupAddr, localInterface);
                CloseLocked();
                return -1;
            }
            if (setsockopt(m_socket, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
                log.Err("join %s failed (%d)", groupAddr, errno);
                CloseLocked();
                return -1;
            }
        }
        return 0;
    }

    /// @brief Close the socket. A Receive() waiting on another thread returns
    /// within one slice (20 ms).
    void Close() {
        m_closing.store(true, std::memory_order_release);
        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        const std::lock_guard<std::mutex> lock(m_mutex);
        CloseLocked();
    }

    /// @brief How long Receive() waits for a datagram; 0 checks once without waiting.
    void SetRecvTimeout(std::chrono::milliseconds timeout) {
        const auto ms = timeout.count();
        m_recvTimeoutMs.store(ms <= 0 ? 0 : (ms > 0x7FFFFFFFLL ? 0x7FFFFFFF : static_cast<int>(ms)),
                              std::memory_order_relaxed);
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override {
        int err = 0;
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            if (m_type != Type::PUB || m_socket < 0 || os.fail()) return -1;
            if (os.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) return -1;
            const uint16_t payloadLen = static_cast<uint16_t>(os.size());

            DmqHeader headerCopy = header;
            headerCopy.SetLength(payloadLen);
            headerCopy.Encode(m_sendBuffer.data());
            if (payloadLen > 0) {
                memcpy(m_sendBuffer.data() + DmqHeader::HEADER_SIZE, os.data(), payloadLen);
            }

            const size_t totalSize = DmqHeader::HEADER_SIZE + payloadLen;
            const ssize_t sent = sendto(m_socket, m_sendBuffer.data(), totalSize, 0,
                                        reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr));
            if (sent == static_cast<ssize_t>(totalSize))
                return 0;
            err = (sent < 0) ? errno : 0;
        }
        DMQ_LOG_WRN(NAME, "sendto failed (%d)", err);
        return -1;
    }

    /// @return 0 on a message, RECEIVE_NO_DATA on timeout, -1 on error or a
    /// malformed datagram (dropped).
    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override {
        is.assign(nullptr, 0);   // nothing until a message arrives
        DeferredLog<> log(NAME);   // first: logs after the lock is released
        // m_recvMutex only: a Send() isn't held up while this waits, and
        // Close() wakes it through m_closing within a slice
        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        if (m_socket < 0 || m_closing.load(std::memory_order_acquire)) return -1;

        const int timeoutMs = m_recvTimeoutMs.load(std::memory_order_relaxed);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        if (m_type != Type::SUB) {
            // A PUB receives nothing: fail, but not at once, or a loop polling
            // it would spin
            if (!m_errLatched) {
                m_errLatched = true;
                log.Err("Receive() on a PUB socket");
            }
            WaitOut(deadline);
            return -1;
        }
        for (;;) {
            if (m_closing.load(std::memory_order_acquire))
                return -1;
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            const int slice = left <= 0 ? 0 : static_cast<int>(std::min<long long>(left, POLL_SLICE_MS));
            struct pollfd pfd{};
            pfd.fd = m_socket;
            pfd.events = POLLIN;
            const int ready = poll(&pfd, 1, slice);
            if (ready > 0)
                break;
            if (ready < 0 && errno != EINTR) {
                // Would fail at once every call: log once per run, wait out the timeout
                const int err = errno;
                if (!m_errLatched) {
                    m_errLatched = true;
                    log.Err("poll failed (%d): waiting out the receive timeout until it recovers", err);
                }
                WaitOut(deadline);
                return -1;
            }
            if (slice == 0)
                return RECEIVE_NO_DATA;
        }
        m_errLatched = false;

        // MSG_TRUNC: return the datagram's real length, so one larger than the
        // buffer is detected and dropped rather than delivered cut short.
        const ssize_t size = recvfrom(m_socket, m_buffer.data(), m_buffer.size(), MSG_TRUNC | MSG_DONTWAIT, NULL, NULL);
        if (size < 0)
            return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? RECEIVE_NO_DATA : -1;

        if (size < static_cast<ssize_t>(DmqHeader::HEADER_SIZE)) return -1;
        if (size > static_cast<ssize_t>(m_buffer.size())) {
            log.Wrn("datagram of %zd bytes exceeds the %zu-byte buffer, dropped", size, m_buffer.size());
            return -1;
        }

        header.Decode(m_buffer.data());
        if (!header.IsValid()) {
            return -1;
        }

        // One datagram is one message: the header length must match exactly.
        const int payloadSize = static_cast<int>(size) - static_cast<int>(DmqHeader::HEADER_SIZE);
        if (header.GetLength() != payloadSize) return -1;
        is.assign(m_buffer.data() + DmqHeader::HEADER_SIZE, header.GetLength());
        return 0;
    }

private:
    static constexpr const char* NAME = "MulticastTransport";
    static constexpr int POLL_SLICE_MS = 20;
    static constexpr int TTL = 3;           ///< Up to two routers away
    /// A whole message (DMQ_MAX_MESSAGE_SIZE) plus header, at most the largest UDP payload
    static constexpr size_t BUFFER_SIZE = (dmq::MAX_MESSAGE_SIZE + DmqHeader::HEADER_SIZE < 65507u)
        ? dmq::MAX_MESSAGE_SIZE + DmqHeader::HEADER_SIZE : 65507u;

    void CloseLocked() {
        if (m_socket != -1) {
            close(m_socket);
            m_socket = -1;
        }
    }

    /// Sleep until `deadline` in slices (Close() cuts it short).
    void WaitOut(std::chrono::steady_clock::time_point deadline) {
        while (!m_closing.load(std::memory_order_acquire)) {
            const auto left = deadline - std::chrono::steady_clock::now();
            if (left <= std::chrono::steady_clock::duration::zero())
                return;
            const auto slice = std::chrono::milliseconds(POLL_SLICE_MS);
            std::this_thread::sleep_for(left < slice ? left : slice);
        }
    }

    int m_socket = -1;
    sockaddr_in m_addr{};
    Type m_type = Type::PUB;
    std::atomic<int> m_recvTimeoutMs{ 1000 };
    std::atomic<bool> m_closing{ false };
    bool m_errLatched = false;  ///< A failing run was logged (m_recvMutex)
    std::vector<char> m_buffer = std::vector<char>(BUFFER_SIZE);       // heap: desktop only
    std::vector<char> m_sendBuffer = std::vector<char>(BUFFER_SIZE);
    std::mutex m_recvMutex;     ///< Receive(); taken before m_mutex
    std::mutex m_mutex;         ///< The socket and its settings; Send()
};

} // namespace dmq::transport

#endif
