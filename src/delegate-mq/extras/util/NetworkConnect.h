#ifndef NETWORK_CONNECT_H
#define NETWORK_CONNECT_H

/// @file NetworkConnect.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief NetworkContext: RAII setup and cleanup of the platform's network stack; empty stubs on bare
/// metal.

/// @brief RAII wrapper to initialize and cleanup network stacks.
/// Instantiate this ONCE at the top of main().
///
/// On bare-metal targets (no OS, no socket stack) the class compiles to
/// empty stubs so that DataBus.h can include this header unconditionally.

// DelegateOpt.h owns the actual platform-header decision and include (see
// its DMQ_NETWORK_CONNECT_DESKTOP_HOST_HEADERS block) so that no library
// file other than DelegateOpt.h ever #includes a platform header directly.
// This header only reads the resulting macro.
#include "delegate-mq/delegate/DelegateOpt.h"

#include <string>

namespace dmq::util {

class NetworkContext
{
public:
    /// @brief Starts the network stack (WinSock on Windows). Check Ok(): if it
    ///        failed, every socket call fails (WSANOTINITIALISED on Windows).
    NetworkContext()
    {
#if defined(DMQ_NETWORK_CONNECT_DESKTOP_HOST_HEADERS) && defined(_WIN32)
        WSADATA wsaData;
        m_error = WSAStartup(MAKEWORD(2, 2), &wsaData);
        if (m_error != 0)
            DMQ_LOG_ERR("NetworkContext", "WSAStartup() failed: %d", m_error);
#endif
    }

    ~NetworkContext()
    {
#if defined(DMQ_NETWORK_CONNECT_DESKTOP_HOST_HEADERS) && defined(_WIN32)
        // Only a successful WSAStartup() is matched by a WSACleanup()
        if (m_error == 0)
            WSACleanup();
#endif
    }

    // One startup, one cleanup: a copy would clean up twice
    NetworkContext(const NetworkContext&) = delete;
    NetworkContext& operator=(const NetworkContext&) = delete;

    /// @brief True if the network stack started (always true where there is
    ///        nothing to start).
    bool Ok() const { return m_error == 0; }

    /// @brief The platform's startup error code (WSAStartup()'s result on
    ///        Windows), 0 on success.
    int GetError() const { return m_error; }

    /// @brief Helper to find the first non-loopback physical IPv4 address.
    /// @return The IP address as a string (e.g. "192.168.1.5") or "127.0.0.1" if none found.
    /// @note Unavailable on embedded RTOS targets (ThreadX/Zephyr/CMSIS-RTOS2)
    /// -- a desktop-only convenience with no embedded equivalent, see
    /// DelegateOpt.h's DMQ_NETWORK_CONNECT_DESKTOP_HOST_HEADERS block --
    /// and always returns "127.0.0.1" there.
    /// FreeRTOS is not in that list: its Win32/POSIX simulator samples
    /// (databus/freertos, os/freertos) use real host sockets on purpose.
    static std::string GetLocalAddress()
    {
#if !defined(DMQ_NETWORK_CONNECT_DESKTOP_HOST_HEADERS)
        return "127.0.0.1";
#elif defined(_WIN32)
        char hostname[256];
        if (gethostname(hostname, sizeof(hostname)) == SOCKET_ERROR) {
            return "127.0.0.1";
        }

        addrinfo hints = {}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;

        if (getaddrinfo(hostname, nullptr, &hints, &res) != 0) {
            return "127.0.0.1";
        }

        std::string firstIp = "127.0.0.1";
        for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
            if (p->ai_addr == nullptr)
                continue;
            char ipStr[INET_ADDRSTRLEN] = {};
            sockaddr_in* ipv4 = reinterpret_cast<sockaddr_in*>(p->ai_addr);
            if (inet_ntop(AF_INET, &(ipv4->sin_addr), ipStr, INET_ADDRSTRLEN) == nullptr)
                continue;
            std::string current(ipStr);
            if (current != "0.0.0.0" && current.find("127.") != 0) {
                firstIp = current;
                break;
            }
        }

        freeaddrinfo(res);
        return firstIp;
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
        struct ifaddrs *ifaddr, *ifa;
        if (getifaddrs(&ifaddr) == -1) {
            return "127.0.0.1";
        }

        std::string firstIp = "127.0.0.1";
        for (ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET)
                continue;
            if (ifa->ifa_flags & IFF_LOOPBACK)
                continue;
            if (!(ifa->ifa_flags & IFF_UP))
                continue;

            char ipStr[INET_ADDRSTRLEN] = {};
            void* addrPtr = &reinterpret_cast<struct sockaddr_in*>(ifa->ifa_addr)->sin_addr;
            if (inet_ntop(AF_INET, addrPtr, ipStr, INET_ADDRSTRLEN) == nullptr)
                continue;
            std::string current(ipStr);
            if (current != "0.0.0.0" && current.find("127.") != 0) {
                firstIp = current;
                break;
            }
        }

        freeifaddrs(ifaddr);
        return firstIp;
#else
        return "127.0.0.1";
#endif
    }

private:
    int m_error = 0;
};

} // namespace dmq::util


#endif // NETWORK_CONNECT_H
