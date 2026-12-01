#ifndef LINUX_MULTICAST_TRANSPORT_H
#define LINUX_MULTICAST_TRANSPORT_H

#include "delegate/DelegateOpt.h"
#include "port/transport/common/ITransport.h"
#include "port/transport/common/DmqHeader.h"

#include <cstring>
#include <cstdlib>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <net/if.h>
#include <fcntl.h>
#include <errno.h>

namespace dmq::transport {

/// @brief Linux Multicast UDP transport implementation for DelegateMQ.
class MulticastTransport : public ITransport
{
public:
    enum class Type { PUB, SUB };

    MulticastTransport() = default;
    ~MulticastTransport() { Close(); }

    int Create(Type type, const char* groupAddr, uint16_t port, const char* localInterface = "0.0.0.0")
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_type = type;
        m_socket = socket(AF_INET, SOCK_DGRAM, 0);
        if (m_socket < 0) return -1;

        int reuse = 1;
        setsockopt(m_socket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

        // ALWAYS enable loopback for testing convenience
        int loop = 1;
        setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

        memset(&m_addr, 0, sizeof(m_addr));
        m_addr.sin_family = AF_INET;
        m_addr.sin_port = htons(port);

        if (type == Type::PUB) {
            m_addr.sin_addr.s_addr = inet_addr(groupAddr);
            
            struct in_addr interface_addr;
            interface_addr.s_addr = inet_addr(localInterface);
            setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_IF, &interface_addr, sizeof(interface_addr));

            int ttl = 3;
            setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
        }
        else {
            m_addr.sin_addr.s_addr = INADDR_ANY;
            if (bind(m_socket, reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr)) < 0) { Close(); return -1; }

            struct ip_mreq mreq;
            mreq.imr_multiaddr.s_addr = inet_addr(groupAddr);
            mreq.imr_interface.s_addr = inet_addr(localInterface);
            if (setsockopt(m_socket, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
                Close(); return -1;
            }

            struct timeval timeout;
            timeout.tv_sec = 1;
            timeout.tv_usec = 0;
            setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        }
        return 0;
    }

    void Close() {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_socket != -1) {
            close(m_socket);
            m_socket = -1;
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

        sendto(m_socket, ss.data(), ss.size(), 0, reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr));
        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override {
        is.assign(nullptr, 0);   // nothing until a message arrives
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type != Type::SUB) return -1;
        // MSG_TRUNC: return the datagram's real length, so one larger than the
        // buffer is detected and dropped rather than delivered cut short.
        ssize_t size = recvfrom(m_socket, m_buffer, sizeof(m_buffer), MSG_TRUNC, NULL, NULL);
        if (size < 0)
            return (errno == EAGAIN || errno == EWOULDBLOCK) ? RECEIVE_NO_DATA : -1;

        if (size < static_cast<ssize_t>(DmqHeader::HEADER_SIZE)) return -1;
        if (size > static_cast<ssize_t>(sizeof(m_buffer))) return -1;   // truncated

        header.Decode(m_buffer);

        if (!header.IsValid()) {
            // std::cerr << "[Multicast] Bad Marker: " << std::hex << header.GetMarker() << std::dec << std::endl;
            return -1;
        }

        // One datagram is one message: the header length must match exactly.
        int payloadSize = static_cast<int>(size) - static_cast<int>(DmqHeader::HEADER_SIZE);
        if (header.GetLength() != payloadSize) return -1;
        is.assign(m_buffer + DmqHeader::HEADER_SIZE, header.GetLength());
        return 0;
    }

private:
    int m_socket = -1;
    sockaddr_in m_addr{};
    Type m_type = Type::PUB;
    static const int BUFFER_SIZE = 4096;
    char m_buffer[BUFFER_SIZE] = { 0 };
    dmq::RecursiveMutex m_mutex;
};

} // namespace dmq::transport

#endif
