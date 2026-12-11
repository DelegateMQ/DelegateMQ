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

#include <chrono>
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

    MulticastTransport(const MulticastTransport&) = delete;
    MulticastTransport& operator=(const MulticastTransport&) = delete;

    int Create(Type type, const char* groupAddr, uint16_t port, const char* localInterface = "0.0.0.0")
    {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        Close();    // a second Create() replaces the socket instead of leaking it

        if (groupAddr == nullptr || localInterface == nullptr) return -1;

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
            if (inet_pton(AF_INET, groupAddr, &m_addr.sin_addr) != 1) {
                Close(); return -1;
            }
            
            struct in_addr interface_addr{};
            if (inet_pton(AF_INET, localInterface, &interface_addr) != 1) {
                Close(); return -1;
            }
            setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_IF, &interface_addr, sizeof(interface_addr));

            int ttl = 3;
            setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
        }
        else {
            m_addr.sin_addr.s_addr = INADDR_ANY;
            if (bind(m_socket, reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr)) < 0) { Close(); return -1; }

            struct ip_mreq mreq{};
            if (inet_pton(AF_INET, groupAddr, &mreq.imr_multiaddr) != 1 ||
                inet_pton(AF_INET, localInterface, &mreq.imr_interface) != 1) {
                Close(); return -1;
            }
            if (setsockopt(m_socket, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
                Close(); return -1;
            }

            struct timeval timeout = ToTimeval(m_recvTimeout);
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

    void SetRecvTimeout(std::chrono::milliseconds timeout) {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_recvTimeout = (timeout.count() < 0) ? std::chrono::milliseconds(0) : timeout;
        if (m_socket != -1 && m_type == Type::SUB) {
            struct timeval tv = ToTimeval(m_recvTimeout);
            setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override {
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type != Type::PUB || m_socket < 0 || os.fail()) return -1;
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) return -1;
        const uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        DmqHeader headerCopy = header;
        headerCopy.SetLength(payloadLen);
        headerCopy.Encode(m_sendBuffer);
        if (payloadLen > 0) {
            memcpy(m_sendBuffer + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        const size_t totalSize = DmqHeader::HEADER_SIZE + payloadLen;
        ssize_t sent = sendto(m_socket, m_sendBuffer, totalSize, 0,
                              reinterpret_cast<struct sockaddr*>(&m_addr), sizeof(m_addr));
        return (sent == static_cast<ssize_t>(totalSize)) ? 0 : -1;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override {
        is.assign(nullptr, 0);   // nothing until a message arrives
        dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type != Type::SUB || m_socket < 0) return -1;
        // MSG_TRUNC: return the datagram's real length, so one larger than the
        // buffer is detected and dropped rather than delivered cut short.
        ssize_t size = recvfrom(m_socket, m_buffer, sizeof(m_buffer), MSG_TRUNC, NULL, NULL);
        if (size < 0)
            return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? RECEIVE_NO_DATA : -1;

        if (size < static_cast<ssize_t>(DmqHeader::HEADER_SIZE)) return -1;
        if (size > static_cast<ssize_t>(sizeof(m_buffer))) return -1;   // truncated

        header.Decode(m_buffer);

        if (!header.IsValid()) {
            return -1;
        }

        // One datagram is one message: the header length must match exactly.
        int payloadSize = static_cast<int>(size) - static_cast<int>(DmqHeader::HEADER_SIZE);
        if (header.GetLength() != payloadSize) return -1;
        is.assign(m_buffer + DmqHeader::HEADER_SIZE, header.GetLength());
        return 0;
    }

private:
    static struct timeval ToTimeval(std::chrono::milliseconds ms) {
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
    std::chrono::milliseconds m_recvTimeout{ 1000 };
    static constexpr size_t BUFFER_SIZE = 4096;
    char m_buffer[BUFFER_SIZE] = { 0 };
    char m_sendBuffer[BUFFER_SIZE] = { 0 };
    dmq::RecursiveMutex m_mutex;
};

} // namespace dmq::transport

#endif
