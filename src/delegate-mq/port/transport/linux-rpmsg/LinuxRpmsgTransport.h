#ifndef DMQ_LINUX_RPMSG_TRANSPORT_H
#define DMQ_LINUX_RPMSG_TRANSPORT_H

/// @file LinuxRpmsgTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Linux host-side RPMsg ITransport over mainline `rpmsg_char`
/// (`/dev/rpmsgX` and `/dev/rpmsg_ctrlX`), pairing with
/// `OpenAmpRpmsgTransport` on an AMP MCU core.
///
/// @details
/// **Status:** Unit-tested on Linux via `AttachFd()` over `socketpair`; not yet
/// validated on Linux+MCU RPMsg hardware.
///
/// **Opening a channel (Linux kernel notes):**
/// - **Linux 5.18+ (`rpmsg-raw` / auto-created device):** call
///   `Create("/dev/rpmsg0")`.
/// - **Linux 4.11+ (`rpmsg_ctrl` dynamic endpoint):** call
///   `CreateEndpoint("/dev/rpmsg_ctrl0", "/dev/rpmsg0", "dmq-rpmsg", src, dst)`.
///   Keeps the control fd open until `Close()` so the kernel retains the
///   endpoint device node, and retries `open()` briefly on `ENOENT` while udev
///   creates the node. The caller supplies the expected `/dev/rpmsgN` path
///   (discoverable via `/sys/class/rpmsg/rpmsg_ctrlX/rpmsgN/name`).
/// - **Testing / custom fd:** call `AttachFd(fd)` with any message-oriented
///   file descriptor (e.g. `socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds)`).
///
/// **Framing & payload limit.** One `Send()` is one RPMsg datagram (`DmqHeader`
/// + payload). Default `MaxPayload` is `DMQ_RPMSG_MAX_PAYLOAD` (486 bytes =
/// 512 - 16 RPMsg header - 10 `DmqHeader`).
///
/// **Reliability.** VirtIO vrings do not drop packets in transit, so prefer
/// `Reliability::UNRELIABLE` without `RetryMonitor`. `m_sendTransport` defaults
/// to `nullptr` (no redundant ACKs); call `SetSendTransport(this)` and
/// `SetTransportMonitor(&monitor)` if you explicitly want ACK tracking.
///
/// @note Desktop/Linux-only (POSIX + `<linux/rpmsg.h>`), header-only and
/// opt-in (not included by DelegateMQ.h).

#if !defined(__linux__)
#error "LinuxRpmsgTransport.h is for Linux; on an MCU use OpenAmpRpmsgTransport.h"
#endif

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/delegate/UnicastDelegate.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include "delegate-mq/port/transport/common/RpmsgError.h"
#include "delegate-mq/port/transport/common/TransportAck.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>
#include <utility>

#if __has_include(<linux/rpmsg.h>)
    #include <linux/rpmsg.h>
    #define DMQ_HAS_LINUX_RPMSG_H 1
#else
    #define DMQ_HAS_LINUX_RPMSG_H 0
#endif

namespace dmq::transport {

/// @brief Linux userspace `rpmsg_char` transport (`ITransport`).
/// @tparam MaxPayload Max serialized payload bytes per message (default 486).
template <size_t MaxPayload = dmq::RPMSG_MAX_PAYLOAD>
class LinuxRpmsgTransport : public ITransport
{
    static_assert(MaxPayload > 0 && MaxPayload <= 65535,
        "LinuxRpmsgTransport: MaxPayload must be 1 to 65535 (header length is 16 bits)");

public:
    static constexpr size_t MAX_FRAME_SIZE = DmqHeader::HEADER_SIZE + MaxPayload;
    static constexpr uint32_t ADDR_ANY = 0xFFFFFFFFu;

    LinuxRpmsgTransport() = default;
    ~LinuxRpmsgTransport() override { Close(); }

    LinuxRpmsgTransport(const LinuxRpmsgTransport&) = delete;
    LinuxRpmsgTransport& operator=(const LinuxRpmsgTransport&) = delete;

    /// @brief Open an existing `/dev/rpmsgX` endpoint device (Linux 5.10+
    /// `rpmsg-raw` or pre-created `rpmsg_char` device).
    /// @return 0 on success, RPMSG_ERR_CLOSED on failure.
    int Create(const char* devicePath)
    {
        if (!devicePath || !*devicePath)
            return RPMSG_ERR_CLOSED;

        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        const std::lock_guard<std::mutex> sendLock(m_sendMutex);
        CloseLocked();

        const int fd = ::open(devicePath, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            DMQ_LOG_ERR("LinuxRpmsgTransport", "open(%s) failed: errno=%d", devicePath, errno);
            return RPMSG_ERR_CLOSED;
        }
        m_fd = fd;
        m_ownsFd = true;
        return 0;
    }

#if DMQ_HAS_LINUX_RPMSG_H
    /// @brief Create a dynamic endpoint via `RPMSG_CREATE_EPT_IOCTL` on
    /// `ctrlPath` (e.g. `/dev/rpmsg_ctrl0`, Linux 4.11+) and open `devicePath`
    /// (e.g. `/dev/rpmsg0`). Keeps `ctrlPath` open until `Close()`.
    /// @return 0 on success, RPMSG_ERR_CLOSED on failure.
    int CreateEndpoint(const char* ctrlPath, const char* devicePath,
                       const char* serviceName,
                       uint32_t srcAddr = ADDR_ANY,
                       uint32_t dstAddr = ADDR_ANY)
    {
        if (!ctrlPath || !*ctrlPath || !devicePath || !*devicePath || !serviceName || !*serviceName)
            return RPMSG_ERR_CLOSED;

        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        const std::lock_guard<std::mutex> sendLock(m_sendMutex);
        CloseLocked();

        const int ctrlFd = ::open(ctrlPath, O_RDWR | O_CLOEXEC);
        if (ctrlFd < 0) {
            DMQ_LOG_ERR("LinuxRpmsgTransport", "open(%s) failed: errno=%d", ctrlPath, errno);
            return RPMSG_ERR_CLOSED;
        }

        struct rpmsg_endpoint_info info{};
        std::snprintf(info.name, sizeof(info.name), "%s", serviceName);
        info.src = srcAddr;
        info.dst = dstAddr;

        if (::ioctl(ctrlFd, RPMSG_CREATE_EPT_IOCTL, &info) < 0) {
            DMQ_LOG_ERR("LinuxRpmsgTransport", "RPMSG_CREATE_EPT_IOCTL(%s) failed: errno=%d", serviceName, errno);
            ::close(ctrlFd);
            return RPMSG_ERR_CLOSED;
        }

        // Retry briefly on ENOENT while udev creates the new /dev/rpmsgN node
        int fd = -1;
        for (int attempt = 0; attempt < 20; ++attempt) {
            fd = ::open(devicePath, O_RDWR | O_CLOEXEC);
            if (fd >= 0 || errno != ENOENT)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (fd < 0) {
            DMQ_LOG_ERR("LinuxRpmsgTransport", "open(%s) failed: errno=%d", devicePath, errno);
            ::close(ctrlFd);
            return RPMSG_ERR_CLOSED;
        }

        m_ctrlFd = ctrlFd;
        m_fd = fd;
        m_ownsFd = true;
        return 0;
    }
#endif

    /// @brief Attach an already-open message-oriented file descriptor (for
    /// custom endpoint setup or hermetic `socketpair` unit tests).
    int AttachFd(int fd, bool takeOwnership = true)
    {
        if (fd < 0)
            return RPMSG_ERR_CLOSED;

        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        const std::lock_guard<std::mutex> sendLock(m_sendMutex);
        CloseLocked();
        m_fd = fd;
        m_ownsFd = takeOwnership;
        return 0;
    }

    /// @brief Close the endpoint (and control fd, if created). Safe to call
    /// more than once. Waits for an in-flight `Receive()` (up to recv timeout).
    void Close()
    {
        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        const std::lock_guard<std::mutex> sendLock(m_sendMutex);
        CloseLocked();
    }

    bool IsOpen() const
    {
        const std::lock_guard<std::mutex> lock(m_sendMutex);
        return m_fd >= 0;
    }

    /// @brief Maximum time Receive() blocks in `poll()` when no packet is
    /// ready. 0 = non-blocking poll. Default DMQ_RPMSG_RECV_TIMEOUT_MS.
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const auto ms = timeout.count();
        const int clamped = ms <= 0 ? 0 : (ms > 0x7FFFFFFFLL ? 0x7FFFFFFF : static_cast<int>(ms));
        m_recvTimeoutMs.store(clamped, std::memory_order_relaxed);
    }

    void SetTransportMonitor(ITransportMonitor* tm)
    {
        const std::lock_guard<std::mutex> lock(m_recvMutex);
        m_transportMonitor = tm;
    }

    /// @brief Where ACKs for received messages are sent. Defaults to `nullptr`
    /// (RPMsg vrings are reliable; pass `this` only if using TransportMonitor).
    void SetSendTransport(ITransport* st)
    {
        const std::lock_guard<std::mutex> lock(m_recvMutex);
        m_sendTransport = st;
    }

    /// @brief Called on the receiving thread (outside send/receive locks, under
    /// its own handler lock) when Receive() encounters a malformed packet or OS
    /// read error. Must not call SetRecvErrorHandler() from inside the callback.
    void SetRecvErrorHandler(dmq::UnicastDelegate<void(RpmsgError)> handler)
    {
        const std::lock_guard<std::mutex> lock(m_handlerMutex);
        m_recvErrorHandler = std::move(handler);
    }

    uint32_t GetSendErrorCount() const noexcept { return m_sendErrors.load(std::memory_order_relaxed); }
    uint32_t GetSendTooLargeCount() const noexcept { return m_sendTooLarge.load(std::memory_order_relaxed); }
    uint32_t GetRecvErrorCount() const noexcept { return m_recvErrors.load(std::memory_order_relaxed); }

    /// @brief Encode `DmqHeader` + payload and write as one RPMsg packet.
    int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        if (os.fail())
            return RPMSG_ERR_BUFFER;

        const std::lock_guard<std::mutex> lock(m_sendMutex);
        if (m_fd < 0)
            return RPMSG_ERR_CLOSED;

        const size_t len = os.size();
        if (len > MaxPayload) {
            m_sendTooLarge.fetch_add(1u, std::memory_order_relaxed);
            return RPMSG_ERR_TOO_LARGE;
        }

        DmqHeader wire = header;
        wire.SetLength(static_cast<uint16_t>(len));
        wire.Encode(reinterpret_cast<char*>(m_txBuf));
        if (len > 0u)
            std::memcpy(m_txBuf + DmqHeader::HEADER_SIZE, os.data(), len);

        const size_t totalLen = DmqHeader::HEADER_SIZE + len;
        ssize_t written = -1;
        do {
            written = ::write(m_fd, m_txBuf, totalLen);
        } while (written < 0 && errno == EINTR);

        if (written != static_cast<ssize_t>(totalLen)) {
            DMQ_LOG_ERR("LinuxRpmsgTransport", "write failed: written=%zd expected=%zu errno=%d",
                        written, totalLen, errno);
            m_sendErrors.fetch_add(1u, std::memory_order_relaxed);
            return RPMSG_ERR_SEND_FAILED;
        }
        return 0;
    }

    /// @brief Wait up to SetRecvTimeout() for one RPMsg packet and decode it.
    /// While closed (or after the remote endpoint hangs up), sleeps one receive
    /// timeout before returning RPMSG_ERR_CLOSED so polling loops never spin.
    int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);
        uint16_t payloadLen = 0u;
        ITransportMonitor* monitor = nullptr;
        ITransport* ackTransport = nullptr;
        bool closedSleep = false;
        bool hasErr = false;
        RpmsgError recvErr = RPMSG_ERR_READ_FAILED;
        const int timeoutMs = m_recvTimeoutMs.load(std::memory_order_relaxed);

        {
            const std::lock_guard<std::mutex> recvLock(m_recvMutex);
            if (m_fd < 0) {
                closedSleep = true;
            } else {
                struct pollfd pfd{};
                pfd.fd = m_fd;
                pfd.events = POLLIN;
                int prc = 0;
                do {
                    prc = ::poll(&pfd, 1, timeoutMs);
                } while (prc < 0 && errno == EINTR);

                if (prc == 0)
                    return RECEIVE_NO_DATA;

                // Drain any readable data (POLLIN) before treating POLLHUP as EOF
                if (prc < 0 || ((pfd.revents & POLLIN) == 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)) {
                    m_recvErrors.fetch_add(1u, std::memory_order_relaxed);
                    hasErr = true;
                    recvErr = RPMSG_ERR_READ_FAILED;
                    const std::lock_guard<std::mutex> sendLock(m_sendMutex);
                    CloseLocked();
                } else {
                    ssize_t n = -1;
                    do {
                        n = ::read(m_fd, m_rxBuf, sizeof(m_rxBuf));
                    } while (n < 0 && errno == EINTR);

                    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                        return RECEIVE_NO_DATA;

                    if (n <= 0) {
                        const int readErr = (n < 0) ? errno : 0;
                        m_recvErrors.fetch_add(1u, std::memory_order_relaxed);
                        hasErr = true;
                        recvErr = RPMSG_ERR_READ_FAILED;
                        if (n == 0 || readErr == ENODEV || readErr == EPIPE ||
                            readErr == EBADF || readErr == ESHUTDOWN || readErr == ENXIO) {
                            const std::lock_guard<std::mutex> sendLock(m_sendMutex);
                            CloseLocked();
                        }
                    } else if (static_cast<size_t>(n) < DmqHeader::HEADER_SIZE) {
                        m_recvErrors.fetch_add(1u, std::memory_order_relaxed);
                        hasErr = true;
                        recvErr = RPMSG_ERR_BAD_PACKET;
                    } else {
                        header.Decode(reinterpret_cast<const char*>(m_rxBuf));
                        payloadLen = header.GetLength();
                        if (!header.IsValid() || payloadLen != static_cast<size_t>(n) - DmqHeader::HEADER_SIZE) {
                            m_recvErrors.fetch_add(1u, std::memory_order_relaxed);
                            hasErr = true;
                            recvErr = RPMSG_ERR_BAD_PACKET;
                        } else {
                            monitor = m_transportMonitor;
                            ackTransport = m_sendTransport;
                        }
                    }
                }
            }
        }

        if (closedSleep) {
            if (timeoutMs > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(timeoutMs));
            return RPMSG_ERR_CLOSED;
        }

        if (hasErr) {
            ReportRecvError(recvErr);
            return static_cast<int>(recvErr);
        }

        if (payloadLen > 0u)
            is.assign(reinterpret_cast<const char*>(m_rxBuf + DmqHeader::HEADER_SIZE), payloadLen);

        AckReceived(header, monitor, ackTransport, "LinuxRpmsgTransport");
        return 0;
    }

private:
    void ReportRecvError(RpmsgError err)
    {
        // Global error hook runs outside all locks
        dmq::ReportError(dmq::ErrorSource::TRANSPORT, static_cast<int>(err), 0, 0, 0, "LinuxRpmsgTransport");
        // Dedicated handler mutex (matching FramedStreamTransport): no copy/heap
        const std::lock_guard<std::mutex> lock(m_handlerMutex);
        if (m_recvErrorHandler)
            m_recvErrorHandler(err);
    }
    void CloseLocked()
    {
        if (m_fd >= 0) {
            if (m_ownsFd)
                ::close(m_fd);
            m_fd = -1;
        }
        if (m_ctrlFd >= 0) {
            ::close(m_ctrlFd);
            m_ctrlFd = -1;
        }
        m_ownsFd = false;
    }

    int m_fd = -1;
    int m_ctrlFd = -1;
    bool m_ownsFd = false;

    ITransport* m_sendTransport = nullptr;        // default: no ACKs over reliable RPMsg
    ITransportMonitor* m_transportMonitor = nullptr;
    dmq::UnicastDelegate<void(RpmsgError)> m_recvErrorHandler;

    std::atomic<int>      m_recvTimeoutMs{ static_cast<int>(dmq::RPMSG_RECV_TIMEOUT.count()) };
    std::atomic<uint32_t> m_sendErrors{ 0u };
    std::atomic<uint32_t> m_sendTooLarge{ 0u };
    std::atomic<uint32_t> m_recvErrors{ 0u };

    // Lock order: m_recvMutex, then m_sendMutex (Receive() may send ACKs)
    mutable std::mutex m_sendMutex;
    std::mutex m_recvMutex;
    std::mutex m_handlerMutex;                    // SetRecvErrorHandler() / ReportRecvError()

    uint8_t m_txBuf[MAX_FRAME_SIZE]{};
    uint8_t m_rxBuf[MAX_FRAME_SIZE]{};
};

} // namespace dmq::transport

#endif // DMQ_LINUX_RPMSG_TRANSPORT_H
