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
#include <windows.h>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace dmq::transport {

class MulticastTransport : public ITransport
{
    XALLOCATOR
public:
    enum class Type { PUB, SUB };

    MulticastTransport() = default;
    ~MulticastTransport() { Close(); }

    MulticastTransport(const MulticastTransport&) = delete;
    MulticastTransport& operator=(const MulticastTransport&) = delete;

    int Create(Type type, LPCSTR groupAddr, USHORT port, LPCSTR localInterface = "0.0.0.0")
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        Close();    // a second Create() replaces the socket instead of leaking it

        if (groupAddr == nullptr || localInterface == nullptr) return -1;

        m_type = type;
        m_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (m_socket == INVALID_SOCKET) return -1;

        int reuse = 1;
        setsockopt(m_socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        int loop = 1;
        setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop), sizeof(loop));

        m_addr = {};
        m_addr.sin_family = AF_INET;
        m_addr.sin_port = htons(port);

        if (type == Type::PUB) {
            if (inet_pton(AF_INET, groupAddr, &m_addr.sin_addr) != 1) {
                Close(); return -1;
            }

            // Disable loopback so we don't receive our own packets
            loop = 0;
            setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop), sizeof(loop));

            in_addr localAddr{};
            if (inet_pton(AF_INET, localInterface, &localAddr) != 1) {
                Close(); return -1;
            }
            setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&localAddr), sizeof(localAddr));
            
            DMQ_LOG_INF("Multicast", "created PUB on %s, group %s:%u",
                        localInterface, groupAddr, static_cast<unsigned>(port));
        }
        else {
            m_addr.sin_addr.s_addr = INADDR_ANY;

            if (::bind(m_socket, reinterpret_cast<sockaddr*>(&m_addr), sizeof(m_addr)) == SOCKET_ERROR) { Close(); return -1; }

            ip_mreq mreq{};
            if (inet_pton(AF_INET, groupAddr, &mreq.imr_multiaddr) != 1 ||
                inet_pton(AF_INET, localInterface, &mreq.imr_interface) != 1) {
                Close(); return -1;
            }
            if (setsockopt(m_socket, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq), sizeof(mreq)) == SOCKET_ERROR) {
                DMQ_LOG_ERR("Multicast", "join failed (%d)", WSAGetLastError());
                Close(); return -1;
            }
            
            setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&m_recvTimeoutMs), sizeof(m_recvTimeoutMs));
            DMQ_LOG_INF("Multicast", "created SUB on %s, group %s:%u",
                        localInterface, groupAddr, static_cast<unsigned>(port));
        }
        return 0;
    }

    void Close() {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_socket != INVALID_SOCKET) {
            closesocket(m_socket);
            m_socket = INVALID_SOCKET;
        }
    }

    void SetRecvTimeout(std::chrono::milliseconds timeout) {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_recvTimeoutMs = (timeout.count() <= 0) ? 0 : static_cast<DWORD>(timeout.count());
        if (m_socket != INVALID_SOCKET && m_type == Type::SUB) {
            setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&m_recvTimeoutMs), sizeof(m_recvTimeoutMs));
        }
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type != Type::PUB || m_socket == INVALID_SOCKET || os.fail()) return -1;
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) return -1;
        const uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        DmqHeader headerCopy = header;
        headerCopy.SetLength(payloadLen);
        headerCopy.Encode(m_sendBuffer);
        if (payloadLen > 0) {
            memcpy(m_sendBuffer + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        const int totalSize = static_cast<int>(DmqHeader::HEADER_SIZE + payloadLen);
        int err = sendto(m_socket, m_sendBuffer, totalSize, 0, reinterpret_cast<sockaddr*>(&m_addr), sizeof(m_addr));
        return (err != SOCKET_ERROR) ? 0 : -1;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override {
        is.assign(nullptr, 0);   // nothing until a message arrives
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type != Type::SUB || m_socket == INVALID_SOCKET) return -1;
        sockaddr_in fromAddr{};
        int addrLen = sizeof(fromAddr);
        int size = recvfrom(m_socket, m_buffer, static_cast<int>(sizeof(m_buffer)), 0,
                            reinterpret_cast<sockaddr*>(&fromAddr), &addrLen);
        
        if (size == SOCKET_ERROR) {
            const int err = WSAGetLastError();
            // WSAEMSGSIZE (datagram larger than the buffer) stays an error
            return (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) ? RECEIVE_NO_DATA : -1;
        }
        if (size < static_cast<int>(DmqHeader::HEADER_SIZE)) return -1;

        header.Decode(m_buffer);

        if (!header.IsValid()) return -1;

        // One datagram is one message: the header length must match exactly.
        int payloadSize = size - static_cast<int>(DmqHeader::HEADER_SIZE);
        if (header.GetLength() != payloadSize) return -1;
        is.assign(m_buffer + DmqHeader::HEADER_SIZE, header.GetLength());
        return 0;
    }

private:
    SOCKET m_socket = INVALID_SOCKET;
    sockaddr_in m_addr{};
    Type m_type = Type::PUB;
    DWORD m_recvTimeoutMs = 1000;
    static constexpr size_t BUFFER_SIZE = 4096;
    char m_buffer[BUFFER_SIZE] = { 0 };
    char m_sendBuffer[BUFFER_SIZE] = { 0 };
    dmq::RecursiveMutex m_mutex;
};

} // namespace dmq::transport

#endif
