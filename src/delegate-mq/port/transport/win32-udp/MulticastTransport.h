#ifndef WIN32_MULTICAST_TRANSPORT_H
#define WIN32_MULTICAST_TRANSPORT_H

#if !defined(_WIN32) && !defined(_WIN64)
#error This code must be compiled as a Win32 or Win64 application.
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include "delegate/DelegateOpt.h"
#include "port/transport/common/ITransport.h"
#include "port/transport/common/DmqHeader.h"
#include <windows.h>
#include <cstdio>

namespace dmq::transport {

class MulticastTransport : public ITransport
{
    XALLOCATOR
public:
    enum class Type { PUB, SUB };

    MulticastTransport() = default;
    ~MulticastTransport() { Close(); }

    int Create(Type type, LPCSTR groupAddr, USHORT port, LPCSTR localInterface = "0.0.0.0")
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_type = type;
        m_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (m_socket == INVALID_SOCKET) return -1;

        int reuse = 1;
        setsockopt(m_socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        int loop = 1;
        setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop), sizeof(loop));

        if (type == Type::PUB) {
            m_addr.sin_family = AF_INET;
            m_addr.sin_port = htons(port);
            inet_pton(AF_INET, groupAddr, &m_addr.sin_addr);

            // Disable loopback so we don't receive our own packets
            loop = 0;
            setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop), sizeof(loop));

            in_addr localAddr;
            inet_pton(AF_INET, localInterface, &localAddr);
            setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&localAddr), sizeof(localAddr));
            
            DMQ_LOG_INF("Multicast", "created PUB on %s, group %s:%u",
                        localInterface ? localInterface : "", groupAddr ? groupAddr : "", static_cast<unsigned>(port));
        }
        else {
            m_addr.sin_family = AF_INET;
            m_addr.sin_port = htons(port);
            m_addr.sin_addr.s_addr = INADDR_ANY;

            if (::bind(m_socket, reinterpret_cast<sockaddr*>(&m_addr), sizeof(m_addr)) == SOCKET_ERROR) { Close(); return -1; }

            ip_mreq mreq;
            inet_pton(AF_INET, groupAddr, &mreq.imr_multiaddr);
            inet_pton(AF_INET, localInterface, &mreq.imr_interface);
            if (setsockopt(m_socket, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq), sizeof(mreq)) == SOCKET_ERROR) {
                DMQ_LOG_ERR("Multicast", "join failed (%d)", WSAGetLastError());
                Close(); return -1;
            }
            
            DWORD timeout = 1000;
            setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
            DMQ_LOG_INF("Multicast", "created SUB on %s, group %s:%u",
                        localInterface ? localInterface : "", groupAddr ? groupAddr : "", static_cast<unsigned>(port));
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

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type != Type::PUB) return -1;
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) return -1;
        DmqHeader headerCopy = header;
        headerCopy.SetLength(static_cast<uint16_t>(payload.size()));

        dmq::ByteWriter ss;
        char headerBuf[DmqHeader::HEADER_SIZE];
        headerCopy.Encode(headerBuf);
        ss.write(headerBuf, DmqHeader::HEADER_SIZE);
        ss.write(payload.data(), payload.size());

        int err = sendto(m_socket, ss.data(), static_cast<int>(ss.size()), 0, reinterpret_cast<sockaddr*>(&m_addr), sizeof(m_addr));
        
        if (err != SOCKET_ERROR) {
            // std::cout << "[Multicast] Sent " << ss.size() << " bytes" << std::endl;
            return 0;
        }
        return -1;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override {
        is.assign(nullptr, 0);   // nothing until a message arrives
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type != Type::SUB) return -1;
        int addrLen = sizeof(m_addr);
        int size = recvfrom(m_socket, m_buffer, sizeof(m_buffer), 0, reinterpret_cast<sockaddr*>(&m_addr), &addrLen);
        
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
    static const int BUFFER_SIZE = 4096;
    char m_buffer[BUFFER_SIZE] = { 0 };
    dmq::RecursiveMutex m_mutex;
};

} // namespace dmq::transport

#endif
