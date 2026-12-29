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
/// `Reliability::UNRELIABLE` without `RetryMonitor`. A received message is
/// ACKed back over this transport by default, as on every transport, so a peer
/// that sends `RELIABLE` gets its ACKs; `SetSendTransport(nullptr)` sends none.
///
/// **Blocking.** Descriptors it opens are non-blocking. `Receive()` waits in
/// slices of at most 50 ms, so `Close()` never waits long for it; `Send()`
/// waits at most `DMQ_RPMSG_SEND_TIMEOUT_MS` for room in a full vring.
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

    /// @brief Open an existing `/dev/rpmsgX` endpoint device (Linux 5.18+
    /// `rpmsg-raw` or pre-created `rpmsg_char` device), non-blocking.
    /// @return 0 on success, RPMSG_ERR_CLOSED on failure (logged).
    int Create(const char* devicePath)
    {
        if (!devicePath || !*devicePath)
            return RPMSG_ERR_CLOSED;

        int err = 0;
        {
            Closing closing(m_closing);
            const std::lock_guard<std::mutex> recvLock(m_recvMutex);
            const std::lock_guard<std::mutex> sendLock(m_sendMutex);
            closing.Release();
            CloseLocked();
            const int fd = ::open(devicePath, O_RDWR | O_CLOEXEC | O_NONBLOCK);
            if (fd < 0) {
                err = errno;
            } else {
                m_fd = fd;
                m_ownsFd = true;
                m_recvErrLatched = false;
            }
        }
        // Logged with no lock held: the log handler may use this transport
        if (err != 0) {
            DMQ_LOG_ERR(NAME, "open(%s) failed: errno=%d", devicePath, err);
            return RPMSG_ERR_CLOSED;
        }
        return 0;
    }

#if DMQ_HAS_LINUX_RPMSG_H
    /// @brief Create a dynamic endpoint via `RPMSG_CREATE_EPT_IOCTL` on
    /// `ctrlPath` (e.g. `/dev/rpmsg_ctrl0`, Linux 4.11+) and open `devicePath`
    /// (e.g. `/dev/rpmsg0`), non-blocking. Keeps `ctrlPath` open until `Close()`.
    /// @param serviceName Must fit the kernel's name field (31 characters); a
    /// longer one is refused rather than cut short, which would never match
    /// the MCU's endpoint.
    /// @return 0 on success, RPMSG_ERR_CLOSED on failure (logged).
    int CreateEndpoint(const char* ctrlPath, const char* devicePath,
                       const char* serviceName,
                       uint32_t srcAddr = ADDR_ANY,
                       uint32_t dstAddr = ADDR_ANY)
    {
        if (!ctrlPath || !*ctrlPath || !devicePath || !*devicePath || !serviceName || !*serviceName)
            return RPMSG_ERR_CLOSED;

        struct rpmsg_endpoint_info info{};
        if (std::strlen(serviceName) >= sizeof(info.name)) {
            DMQ_LOG_ERR(NAME, "service name \"%s\" is too long (at most %u characters)",
                        serviceName, static_cast<unsigned>(sizeof(info.name) - 1u));
            return RPMSG_ERR_CLOSED;
        }
        std::memcpy(info.name, serviceName, std::strlen(serviceName) + 1u);
        info.src = srcAddr;
        info.dst = dstAddr;

        const char* what = nullptr;     // the step that failed, logged after the locks
        const char* path = nullptr;
        int err = 0;
        {
            Closing closing(m_closing);
            const std::lock_guard<std::mutex> recvLock(m_recvMutex);
            const std::lock_guard<std::mutex> sendLock(m_sendMutex);
            closing.Release();
            CloseLocked();

            const int ctrlFd = ::open(ctrlPath, O_RDWR | O_CLOEXEC);
            if (ctrlFd < 0) {
                what = "open";
                path = ctrlPath;
                err = errno;
            } else if (::ioctl(ctrlFd, RPMSG_CREATE_EPT_IOCTL, &info) < 0) {
                what = "RPMSG_CREATE_EPT_IOCTL";
                path = serviceName;
                err = errno;
                (void)::close(ctrlFd);  // nothing to do about a failed close
            } else {
                // Retry briefly on ENOENT while udev creates the new /dev/rpmsgN node
                int fd = -1;
                for (int attempt = 0; attempt < 20; ++attempt) {
                    fd = ::open(devicePath, O_RDWR | O_CLOEXEC | O_NONBLOCK);
                    if (fd >= 0 || errno != ENOENT)
                        break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                if (fd < 0) {
                    what = "open";
                    path = devicePath;
                    err = errno;
                    (void)::close(ctrlFd);
                } else {
                    m_ctrlFd = ctrlFd;
                    m_fd = fd;
                    m_ownsFd = true;
                    m_recvErrLatched = false;
                }
            }
        }
        if (what != nullptr) {
            DMQ_LOG_ERR(NAME, "%s(%s) failed: errno=%d", what, path, err);
            return RPMSG_ERR_CLOSED;
        }
        return 0;
    }
#endif

    /// @brief Attach an already-open message-oriented file descriptor (for
    /// custom endpoint setup or hermetic `socketpair` unit tests). Its flags
    /// are left as they are: Send() and Receive() poll before they write or
    /// read, so a blocking descriptor works too.
    int AttachFd(int fd, bool takeOwnership = true)
    {
        if (fd < 0)
            return RPMSG_ERR_CLOSED;

        Closing closing(m_closing);
        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        const std::lock_guard<std::mutex> sendLock(m_sendMutex);
        closing.Release();
        CloseLocked();
        m_fd = fd;
        m_ownsFd = takeOwnership;
        m_recvErrLatched = false;
        return 0;
    }

    /// @brief Close the endpoint (and control fd, if created). Safe to call
    /// more than once. A Receive() or Send() in progress on another thread
    /// gives way within 50 ms.
    void Close()
    {
        Closing closing(m_closing);
        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        const std::lock_guard<std::mutex> sendLock(m_sendMutex);
        closing.Release();
        CloseLocked();
    }

    bool IsOpen() const
    {
        const std::lock_guard<std::mutex> lock(m_sendMutex);
        return m_fd >= 0;
    }

    /// @brief Maximum time Receive() waits for a packet when none is ready.
    /// 0 = check once without waiting. Default DMQ_RPMSG_RECV_TIMEOUT_MS.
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

    /// @brief Where ACKs for received messages are sent: this transport by
    /// default; nullptr sends none (the peer then mustn't send `RELIABLE`:
    /// its messages would time out).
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
    /// Waits up to DMQ_RPMSG_SEND_TIMEOUT_MS for room when the vring is full
    /// (the MCU isn't reading).
    /// @return 0 on success, or RPMSG_ERR_BUFFER, RPMSG_ERR_CLOSED,
    /// RPMSG_ERR_TOO_LARGE, or RPMSG_ERR_SEND_FAILED (logged).
    int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        if (os.fail())
            return RPMSG_ERR_BUFFER;

        ssize_t written = -1;
        size_t totalLen = 0;
        int err = 0;
        bool closing = false;
        {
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

            totalLen = DmqHeader::HEADER_SIZE + len;
            const auto deadline = std::chrono::steady_clock::now() + dmq::RPMSG_SEND_TIMEOUT;
            for (;;) {
                if (m_closing.load(std::memory_order_acquire) != 0u) {
                    closing = true;     // Close() or Create() waits for the lock
                    break;
                }
                // Wait for room first: a blocking descriptor's write() would
                // otherwise wait for good on an MCU that stopped reading
                struct pollfd pfd{};
                pfd.fd = m_fd;
                pfd.events = POLLOUT;
                const int prc = ::poll(&pfd, 1, SliceMs(deadline));
                if (prc < 0) {
                    if (errno == EINTR)
                        continue;
                    err = errno;
                    break;
                }
                // Checked before POLLOUT: a hung-up socket reports both, and
                // the write would only fail (or, on a pipe or stream socket,
                // raise SIGPIPE)
                if (prc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                    err = EPIPE;    // the endpoint is gone
                    break;
                }
                if (prc > 0 && (pfd.revents & POLLOUT) != 0) {
                    written = ::write(m_fd, m_txBuf, totalLen);
                    if (written >= 0)
                        break;
                    if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                        err = errno;
                        break;
                    }
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    err = ETIMEDOUT;
                    break;
                }
            }
            if (closing)
                return RPMSG_ERR_CLOSED;
            if (written != static_cast<ssize_t>(totalLen))
                m_sendErrors.fetch_add(1u, std::memory_order_relaxed);
        }

        if (written != static_cast<ssize_t>(totalLen)) {
            // Logged with no lock held: the log handler may use this transport
            DMQ_LOG_ERR(NAME, "write failed: written=%zd expected=%zu errno=%d", written, totalLen, err);
            return RPMSG_ERR_SEND_FAILED;
        }
        return 0;
    }

    /// @brief Wait up to SetRecvTimeout() for one RPMsg packet and decode it.
    /// While closed (or after the remote endpoint hangs up), sleeps one receive
    /// timeout before returning RPMSG_ERR_CLOSED so polling loops never spin.
    /// A `poll()` or `read()` failure that isn't a hang-up keeps the endpoint
    /// open: it is reported once per run of failures (RPMSG_ERR_READ_FAILED)
    /// and the rest of the timeout slept out, so a polling loop doesn't spin.
    int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);
        uint16_t payloadLen = 0u;
        ITransportMonitor* monitor = nullptr;
        ITransport* ackTransport = nullptr;
        bool closedSleep = false;
        bool hasErr = false;
        bool report = true;
        int osErr = 0;
        RpmsgError recvErr = RPMSG_ERR_READ_FAILED;
        const int timeoutMs = m_recvTimeoutMs.load(std::memory_order_relaxed);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

        {
            const std::lock_guard<std::mutex> recvLock(m_recvMutex);
            if (m_fd < 0) {
                closedSleep = true;
            } else {
                // Poll in slices against one deadline: a signal doesn't restart
                // the wait, and Close() gets the lock within a slice
                struct pollfd pfd{};
                int prc = 0;
                for (;;) {
                    if (m_closing.load(std::memory_order_acquire) != 0u)
                        return RPMSG_ERR_CLOSED;
                    pfd = pollfd{};
                    pfd.fd = m_fd;
                    pfd.events = POLLIN;
                    prc = ::poll(&pfd, 1, SliceMs(deadline));
                    if (prc < 0 && errno == EINTR)
                        continue;
                    if (prc != 0 || std::chrono::steady_clock::now() >= deadline)
                        break;
                }

                if (prc == 0)
                    return RECEIVE_NO_DATA;

                if (prc < 0) {
                    // A failing poll() isn't a hang-up: keep the endpoint
                    osErr = errno;
                    hasErr = true;
                    report = TakeRecvErrLatch();
                } else if ((pfd.revents & POLLIN) == 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                    // Drain any readable data (POLLIN) before treating POLLHUP as EOF
                    m_recvErrors.fetch_add(1u, std::memory_order_relaxed);
                    hasErr = true;
                    const std::lock_guard<std::mutex> sendLock(m_sendMutex);
                    CloseLocked();
                } else {
                    ssize_t n = -1;
                    do {
                        n = ::read(m_fd, m_rxBuf, sizeof(m_rxBuf));
                    } while (n < 0 && errno == EINTR);

                    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                        return RECEIVE_NO_DATA;     // a spurious wake-up

                    if (n <= 0) {
                        const int readErr = (n < 0) ? errno : 0;
                        hasErr = true;
                        if (n == 0 || readErr == ENODEV || readErr == EPIPE ||
                            readErr == EBADF || readErr == ESHUTDOWN || readErr == ENXIO ||
                            readErr == ECONNRESET || readErr == ENOTCONN) {
                            // The endpoint is gone (a peer that closed with data unread resets)
                            m_recvErrors.fetch_add(1u, std::memory_order_relaxed);
                            const std::lock_guard<std::mutex> sendLock(m_sendMutex);
                            CloseLocked();
                        } else {
                            // EIO and the like: the endpoint stays; don't spin on it
                            osErr = readErr;
                            report = TakeRecvErrLatch();
                        }
                    } else if (static_cast<size_t>(n) < DmqHeader::HEADER_SIZE) {
                        m_recvErrors.fetch_add(1u, std::memory_order_relaxed);
                        hasErr = true;
                        recvErr = RPMSG_ERR_BAD_PACKET;
                        m_recvErrLatched = false;
                    } else {
                        m_recvErrLatched = false;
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
            if (osErr != 0) {
                // A failure that would fail at once again: sleep out the rest
                // of the timeout, outside the lock, so the caller can't spin
                if (report) {
                    DMQ_LOG_ERR(NAME, "receive failed: errno=%d (reported once until a packet arrives)", osErr);
                    ReportRecvError(recvErr, osErr);
                }
                // In slices, so a Close() waiting to join this thread isn't held up.
                // IsOpen() too: a Close() that got the locks meanwhile has already
                // released m_closing.
                while (m_closing.load(std::memory_order_acquire) == 0u && IsOpen()) {
                    const int ms = SliceMs(deadline);
                    if (ms <= 0)
                        break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                }
                return static_cast<int>(recvErr);
            }
            ReportRecvError(recvErr, osErr);
            return static_cast<int>(recvErr);
        }

        if (payloadLen > 0u)
            is.assign(reinterpret_cast<const char*>(m_rxBuf + DmqHeader::HEADER_SIZE), payloadLen);

        AckReceived(header, monitor, ackTransport, NAME);
        return 0;
    }

private:
    static constexpr const char* NAME = "LinuxRpmsgTransport";
    /// Longest single poll() wait, so Close() and Create() aren't held up
    static constexpr int RECV_SLICE_MS = 50;

    /// poll() timeout for the next slice before `deadline` (0 once it passed)
    static int SliceMs(std::chrono::steady_clock::time_point deadline)
    {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0)
            return 0;
        return left > RECV_SLICE_MS ? RECV_SLICE_MS : static_cast<int>(left);
    }

    /// Receive lock held. True if this failure starts a run (report it).
    bool TakeRecvErrLatch()
    {
        m_recvErrors.fetch_add(1u, std::memory_order_relaxed);
        const bool first = !m_recvErrLatched;
        m_recvErrLatched = true;
        return first;
    }

    /// @param aux The errno behind it, if any
    void ReportRecvError(RpmsgError err, int aux = 0)
    {
        // Global error hook runs outside all locks
        dmq::ReportError(dmq::ErrorSource::TRANSPORT, static_cast<int>(err), aux, 0, 0, NAME);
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

    ITransport* m_sendTransport = this;           // ACKs go back over this transport
    ITransportMonitor* m_transportMonitor = nullptr;
    dmq::UnicastDelegate<void(RpmsgError)> m_recvErrorHandler;

    std::atomic<int>      m_recvTimeoutMs{ static_cast<int>(dmq::RPMSG_RECV_TIMEOUT.count()) };
    std::atomic<uint32_t> m_sendErrors{ 0u };
    std::atomic<uint32_t> m_sendTooLarge{ 0u };
    std::atomic<uint32_t> m_recvErrors{ 0u };
    bool m_recvErrLatched = false;                // a failing poll()/read() run reported (receive lock)

    /// Close(), Create() and AttachFd() calls waiting for the locks:
    /// while any is, Receive() and Send() give way within a slice. A count, so
    /// one call finishing doesn't hide another that still waits.
    std::atomic<uint32_t> m_closing{ 0u };

    /// Counts the calling Close()/Create() in m_closing until it holds both
    /// locks (Release()): from then on no Receive() or Send() is inside its
    /// wait, and one that gets the locks next must not see the call as
    /// still closing. The destructor releases it on an early exit.
    struct Closing {
        std::atomic<uint32_t>& count;
        bool active = true;
        explicit Closing(std::atomic<uint32_t>& c) : count(c) { count.fetch_add(1u, std::memory_order_acq_rel); }
        void Release()
        {
            if (active) {
                active = false;
                count.fetch_sub(1u, std::memory_order_acq_rel);
            }
        }
        ~Closing() { Release(); }
        Closing(const Closing&) = delete;
        Closing& operator=(const Closing&) = delete;
    };

    // Lock order: m_recvMutex, then m_sendMutex (Receive() may send ACKs)
    mutable std::mutex m_sendMutex;
    std::mutex m_recvMutex;
    std::mutex m_handlerMutex;                    // SetRecvErrorHandler() / ReportRecvError()

    uint8_t m_txBuf[MAX_FRAME_SIZE]{};
    uint8_t m_rxBuf[MAX_FRAME_SIZE]{};
};

} // namespace dmq::transport

#endif // DMQ_LINUX_RPMSG_TRANSPORT_H
