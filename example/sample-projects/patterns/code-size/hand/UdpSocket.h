#ifndef CODE_SIZE_HAND_UDP_SOCKET_H
#define CODE_SIZE_HAND_UDP_SOCKET_H

/// @file
/// @brief Not counted. A thin UDP socket over Winsock or BSD sockets, so the
/// hand-coded version builds on Windows and Linux. A single-platform project
/// would write less of this, so leaving it out keeps the comparison
/// conservative. SendTo() also holds the harness's loss injection.

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include "Harness.h"
#include <cstdint>
#include <cstring>

struct Endpoint
{
    sockaddr_in addr{};

    uint64_t Key() const { return (static_cast<uint64_t>(addr.sin_addr.s_addr) << 16) | addr.sin_port; }
};

inline Endpoint MakeEndpoint(const char* ip, uint16_t port)
{
    Endpoint e;
    e.addr.sin_family = AF_INET;
    e.addr.sin_port = htons(port);
    inet_pton(AF_INET, ip, &e.addr.sin_addr);
    return e;
}

class UdpSocket
{
public:
    UdpSocket()
    {
#ifdef _WIN32
        static const bool started = [] {
            WSADATA wsa;
            return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
        }();
        (void)started;
#endif
    }

    ~UdpSocket() { Close(); }

    /// Bind to `port` on all interfaces (0: any free port).
    bool Open(uint16_t port)
    {
        m_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (!Valid())
            return false;
#ifdef _WIN32
        // Otherwise an ICMP "port unreachable" fails the next recvfrom()
        BOOL reportReset = FALSE;
        DWORD bytes = 0;
        WSAIoctl(m_fd, _WSAIOW(IOC_VENDOR, 12), &reportReset, sizeof(reportReset), nullptr, 0, &bytes, nullptr, nullptr);
#endif
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = htons(port);
        return bind(m_fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0;
    }

    void Close()
    {
        if (!Valid())
            return;
#ifdef _WIN32
        closesocket(m_fd);
#else
        close(m_fd);
#endif
        m_fd = INVALID;
    }

    int SendTo(const uint8_t* data, size_t size, const Endpoint& to)
    {
        if (ShouldDrop(size > 0 && data[0] == 2))   // 2: FRAME_ACK in Protocol.h
            return static_cast<int>(size);          // as if the network lost it
        return static_cast<int>(sendto(m_fd, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
                                       reinterpret_cast<const sockaddr*>(&to.addr), sizeof(to.addr)));
    }

    /// Bytes received, 0 on timeout, < 0 on error.
    int RecvFrom(uint8_t* buffer, size_t size, Endpoint& from, int timeoutMs)
    {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(m_fd, &readable);
        timeval tv{ timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
        const int ready = select(static_cast<int>(m_fd) + 1, &readable, nullptr, nullptr, &tv);
        if (ready <= 0)
            return ready;
        socklen_t len = sizeof(from.addr);
        return static_cast<int>(recvfrom(m_fd, reinterpret_cast<char*>(buffer), static_cast<int>(size), 0,
                                         reinterpret_cast<sockaddr*>(&from.addr), &len));
    }

private:
#ifdef _WIN32
    using Fd = SOCKET;
    static constexpr Fd INVALID = INVALID_SOCKET;
#else
    using Fd = int;
    static constexpr Fd INVALID = -1;
#endif
    bool Valid() const { return m_fd != INVALID; }

    Fd m_fd = INVALID;
};

#endif
