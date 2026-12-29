#ifndef WIN32_MULTICAST_TRANSPORT_H
#define WIN32_MULTICAST_TRANSPORT_H

/// @file MulticastTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Win32 multicast UDP transport: PUB sends to a multicast group, SUB joins it.

#if !defined(_WIN32) && !defined(_WIN64)
#error This code must be compiled as a Win32 or Win64 application.
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/DeferredLog.h"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace dmq::transport {

/// @brief Win32 multicast UDP transport for DelegateMQ. Needs a live
/// `dmq::util::NetworkContext` (WSAStartup).
/// @details PUB sends to the group (TTL 3; loopback off, so it doesn't hear
/// itself); SUB joins it on `localInterface`. Receive() waits up to the receive
/// timeout (default 1 s, 0 = check once without waiting) in short slices, so
/// Close() from another thread returns promptly.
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
    int Create(Type type, LPCSTR groupAddr, USHORT port, LPCSTR localInterface = "0.0.0.0")
    {
        // First: logs after the locks are released. Four lines: a PUB can warn
        // about three socket options before its "created" line
        DeferredLog<4> log(NAME);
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
        m_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (m_socket == INVALID_SOCKET) {
            log.Err("socket failed (%d)", WSAGetLastError());
            return -1;
        }

        // Best effort: without it a second SUB on the port can't bind
        int reuse = 1;
        if (setsockopt(m_socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse)) == SOCKET_ERROR)
            log.Wrn("SO_REUSEADDR refused (%d)", WSAGetLastError());

        m_addr = {};
        m_addr.sin_family = AF_INET;
        m_addr.sin_port = htons(port);

        if (type == Type::PUB) {
            in_addr localAddr{};
            if (inet_pton(AF_INET, groupAddr, &m_addr.sin_addr) != 1 ||
                inet_pton(AF_INET, localInterface, &localAddr) != 1) {
                log.Err("invalid address (group %s, interface %s)", groupAddr, localInterface);
                CloseLocked();
                return -1;
            }

            // Loopback off, so we don't receive our own packets (best effort)
            int loop = 0;
            if (setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop), sizeof(loop)) == SOCKET_ERROR)
                log.Wrn("IP_MULTICAST_LOOP refused (%d)", WSAGetLastError());

            // The interface matters: without it the group goes out the default route
            if (setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&localAddr), sizeof(localAddr)) == SOCKET_ERROR) {
                log.Err("IP_MULTICAST_IF %s refused (%d)", localInterface, WSAGetLastError());
                CloseLocked();
                return -1;
            }
            DWORD ttl = TTL;
            if (setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl)) == SOCKET_ERROR)
                log.Wrn("IP_MULTICAST_TTL refused (%d): the system default (1) applies", WSAGetLastError());

            log.Inf("created PUB on %s, group %s:%u",
                    localInterface, groupAddr, static_cast<unsigned>(port));
        }
        else {
            m_addr.sin_addr.s_addr = INADDR_ANY;
            if (::bind(m_socket, reinterpret_cast<sockaddr*>(&m_addr), sizeof(m_addr)) == SOCKET_ERROR) {
                log.Err("bind to port %u failed (%d)", static_cast<unsigned>(port), WSAGetLastError());
                CloseLocked();
                return -1;
            }

            ip_mreq mreq{};
            if (inet_pton(AF_INET, groupAddr, &mreq.imr_multiaddr) != 1 ||
                inet_pton(AF_INET, localInterface, &mreq.imr_interface) != 1) {
                log.Err("invalid address (group %s, interface %s)", groupAddr, localInterface);
                CloseLocked();
                return -1;
            }
            if (setsockopt(m_socket, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq), sizeof(mreq)) == SOCKET_ERROR) {
                log.Err("join %s failed (%d)", groupAddr, WSAGetLastError());
                CloseLocked();
                return -1;
            }
            // Only a safety net: Receive() waits in WSAPoll(), so recvfrom()
            // finds a datagram ready. A short SO_RCVTIMEO would make afd.sys
            // drop datagrams (see Win32UdpTransport).
            DWORD safetyTimeout = 1000;
            if (setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&safetyTimeout), sizeof(safetyTimeout)) == SOCKET_ERROR)
                log.Wrn("SO_RCVTIMEO refused (%d)", WSAGetLastError());
            log.Inf("created SUB on %s, group %s:%u",
                    localInterface, groupAddr, static_cast<unsigned>(port));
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
            if (m_type != Type::PUB || m_socket == INVALID_SOCKET || os.fail()) return -1;
            if (os.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) return -1;
            const uint16_t payloadLen = static_cast<uint16_t>(os.size());

            DmqHeader headerCopy = header;
            headerCopy.SetLength(payloadLen);
            headerCopy.Encode(m_sendBuffer.data());
            if (payloadLen > 0) {
                memcpy(m_sendBuffer.data() + DmqHeader::HEADER_SIZE, os.data(), payloadLen);
            }

            const int totalSize = static_cast<int>(DmqHeader::HEADER_SIZE + payloadLen);
            const int sent = sendto(m_socket, m_sendBuffer.data(), totalSize, 0,
                                    reinterpret_cast<sockaddr*>(&m_addr), sizeof(m_addr));
            if (sent == totalSize)
                return 0;
            err = (sent == SOCKET_ERROR) ? WSAGetLastError() : 0;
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
        if (m_socket == INVALID_SOCKET || m_closing.load(std::memory_order_acquire)) return -1;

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
            const int slice = left <= 0 ? 0 : (left < POLL_SLICE_MS ? static_cast<int>(left) : POLL_SLICE_MS);
            WSAPOLLFD pfd{};
            pfd.fd = m_socket;
            pfd.events = POLLRDNORM;
            const int ready = WSAPoll(&pfd, 1, slice);
            if (ready > 0)
                break;
            if (ready == SOCKET_ERROR) {
                // Would fail at once every call: log once per run, wait out the timeout
                const int err = WSAGetLastError();
                if (!m_errLatched) {
                    m_errLatched = true;
                    log.Err("WSAPoll failed (%d): waiting out the receive timeout until it recovers", err);
                }
                WaitOut(deadline);
                return -1;
            }
            if (slice == 0)
                return RECEIVE_NO_DATA;
        }
        m_errLatched = false;

        sockaddr_in fromAddr{};
        int addrLen = sizeof(fromAddr);
        const int size = recvfrom(m_socket, m_buffer.data(), static_cast<int>(m_buffer.size()), 0,
                                  reinterpret_cast<sockaddr*>(&fromAddr), &addrLen);
        if (size == SOCKET_ERROR) {
            const int err = WSAGetLastError();
            if (err == WSAEMSGSIZE)
                log.Wrn("datagram exceeds the %u-byte buffer, dropped", static_cast<unsigned>(m_buffer.size()));
            return (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) ? RECEIVE_NO_DATA : -1;
        }
        if (size < static_cast<int>(DmqHeader::HEADER_SIZE)) return -1;

        header.Decode(m_buffer.data());
        if (!header.IsValid()) return -1;

        // One datagram is one message: the header length must match exactly.
        const int payloadSize = size - static_cast<int>(DmqHeader::HEADER_SIZE);
        if (header.GetLength() != payloadSize) return -1;
        is.assign(m_buffer.data() + DmqHeader::HEADER_SIZE, header.GetLength());
        return 0;
    }

private:
    static constexpr const char* NAME = "MulticastTransport";
    static constexpr int POLL_SLICE_MS = 20;
    static constexpr DWORD TTL = 3;         ///< Up to two routers away (as on Linux)
    /// A whole message (DMQ_MAX_MESSAGE_SIZE) plus header, at most the largest UDP payload
    static constexpr size_t BUFFER_SIZE = (dmq::MAX_MESSAGE_SIZE + DmqHeader::HEADER_SIZE < 65507u)
        ? dmq::MAX_MESSAGE_SIZE + DmqHeader::HEADER_SIZE : 65507u;

    void CloseLocked() {
        if (m_socket != INVALID_SOCKET) {
            closesocket(m_socket);
            m_socket = INVALID_SOCKET;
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

    SOCKET m_socket = INVALID_SOCKET;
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
