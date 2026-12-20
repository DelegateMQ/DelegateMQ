#ifndef DMQ_SOCKETCAN_BUS_H
#define DMQ_SOCKETCAN_BUS_H

/// @file SocketCanBus.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Linux SocketCAN (`PF_CAN`, `CAN_RAW`) `ICanBus` adapter for
/// `IsoTpTransport`, supporting both Classic CAN (8 B) and CAN-FD (64 B).
///
/// @details
/// Works identically against virtual CAN interfaces (`vcan0`, zero hardware)
/// and real USB-CAN / CAN-FD adapters (`can0`, e.g. gs_usb/CANable, PEAK PCAN):
///
/// @code
/// // Virtual CAN-FD setup on Linux (zero hardware):
/// //   sudo modprobe vcan
/// //   sudo ip link add dev vcan0 type vcan
/// //   sudo ip link set up vcan0 mtu 72
///
/// dmq::transport::SocketCanBus bus;
/// bus.Open("vcan0", /*enableFd=*/true);
/// bus.SetFilter(0x101, /*isExtended=*/false);  // optional kernel-level RX filter
///
/// dmq::transport::IsoTpTransport<> transport;
/// dmq::transport::IsoTpConfig cfg{};
/// cfg.txId = 0x100; cfg.rxId = 0x101; cfg.useFd = true;
/// transport.Create(bus, cfg);
/// @endcode
///
/// Frames the kernel dropped on this socket (receive buffer full) are counted
/// and handed to the caller by `TakeFault()`; `IsoTpTransport` reports them.

#if !defined(__linux__)
    #error "SocketCanBus.h requires Linux (SocketCAN)"
#endif

#include "CanFrame.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportError.h"

#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <poll.h>
#include <unistd.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace dmq::transport {

class SocketCanBus : public ICanBus
{
public:
    SocketCanBus() = default;
    ~SocketCanBus() override { Close(); }

    SocketCanBus(const SocketCanBus&) = delete;
    SocketCanBus& operator=(const SocketCanBus&) = delete;

    /// @brief Open and bind a SocketCAN interface (e.g. "vcan0", "can0").
    /// @param ifName Linux network interface name (shorter than IFNAMSIZ).
    /// @param enableFd Enable CAN-FD frames if the interface supports them
    ///        (MTU 72); on a classic interface the bus stays classic, and
    ///        MaxFrameLen() reports 8.
    /// @param recvOwnMsgs Enable CAN_RAW_RECV_OWN_MSGS (useful for single-socket loopback tests).
    /// @param enableBrs Set the bit rate switch on CAN-FD frames: the data phase
    ///        then runs at the interface's data bit rate (`ip link ... dbitrate`),
    ///        which must be configured. Off by default, as in `Stm32FdcanBus`.
    /// @return 0 on success, -1 on failure (bad name, no such interface, a
    ///         requested socket option refused, bind failed).
    int Open(const char* ifName, bool enableFd = false, bool recvOwnMsgs = false, bool enableBrs = false)
    {
        if (ifName == nullptr || ifName[0] == '\0' || std::strlen(ifName) >= IFNAMSIZ) {
            return -1;
        }

        // Close and open under the locks Close() takes, in its order: two
        // Open()s at once can't both open a descriptor (one would leak)
        const Closing closing(m_closing);
        const std::lock_guard<std::mutex> sendLock(m_sendMutex);
        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        const std::lock_guard<std::mutex> lock(m_mutex);
        CloseLocked();

        const int fd = ::socket(PF_CAN, SOCK_RAW, CAN_RAW);
        if (fd < 0) {
            return -1;
        }

        struct ifreq ifr{};
        std::strncpy(ifr.ifr_name, ifName, IFNAMSIZ - 1u);
        if (::ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
            ::close(fd);
            return -1;
        }

        bool fdEnabled = false;
        if (enableFd) {
            // CAN_RAW_FD_FRAMES succeeds on any interface (it's a socket flag),
            // so check the interface itself: CAN-FD needs MTU CANFD_MTU (72).
            // A classic interface (MTU 16) rejects every canfd_frame write.
            struct ifreq mtuReq{};
            std::strncpy(mtuReq.ifr_name, ifName, IFNAMSIZ - 1u);
            const bool fdCapable = (::ioctl(fd, SIOCGIFMTU, &mtuReq) == 0) &&
                                   (mtuReq.ifr_mtu == static_cast<int>(CANFD_MTU));
            int enable = 1;
            if (fdCapable &&
                ::setsockopt(fd, SOL_CAN_RAW, CAN_RAW_FD_FRAMES, &enable, sizeof(enable)) == 0) {
                fdEnabled = true;
            }
        }

        if (recvOwnMsgs) {
            // Asked for: a loopback test without it would wait for frames that never come
            int own = 1;
            if (::setsockopt(fd, SOL_CAN_RAW, CAN_RAW_RECV_OWN_MSGS, &own, sizeof(own)) != 0) {
                ::close(fd);
                return -1;
            }
        }

        // Ask the kernel for its count of frames dropped on this socket
        // (receive buffer full), delivered with each read: TakeFault() hands
        // out new drops. Optional: without it nothing is counted.
        {
            int ovfl = 1;
            (void)::setsockopt(fd, SOL_SOCKET, SO_RXQ_OVFL, &ovfl, sizeof(ovfl));
        }

        struct sockaddr_can addr{};
        addr.can_family = AF_CAN;
        addr.can_ifindex = ifr.ifr_ifindex;
        if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
            ::close(fd);
            return -1;
        }

        m_isFd.store(fdEnabled, std::memory_order_relaxed);
        m_enableBrs = enableBrs;
        m_fd = fd;
        return 0;
    }

    /// @brief Optional kernel-level acceptance filter for one CAN ID (reduces wakeups on busy buses).
    int SetFilter(uint32_t rxId, bool isExtended = false)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_fd < 0) {
            return -1;
        }
        struct can_filter filter{};
        if (isExtended) {
            filter.can_id = (rxId & CAN_EFF_MASK) | CAN_EFF_FLAG;
            filter.can_mask = CAN_EFF_MASK | CAN_EFF_FLAG | CAN_RTR_FLAG;
        } else {
            filter.can_id = rxId & CAN_SFF_MASK;
            filter.can_mask = CAN_SFF_MASK | CAN_EFF_FLAG | CAN_RTR_FLAG;
        }
        return (::setsockopt(m_fd, SOL_CAN_RAW, CAN_RAW_FILTER, &filter, sizeof(filter)) == 0) ? 0 : -1;
    }

    /// @brief Close the SocketCAN descriptor.
    /// @details Waits for a SendFrame() or RecvFrame() in progress to return
    /// first (RecvFrame() checks for Close() every RECV_SLICE_MS), so neither
    /// ever uses a descriptor number the process has reused for something else.
    void Close()
    {
        const Closing closing(m_closing);
        const std::lock_guard<std::mutex> sendLock(m_sendMutex);
        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        const std::lock_guard<std::mutex> lock(m_mutex);
        CloseLocked();
    }

private:
    /// Caller holds m_sendMutex, m_recvMutex and m_mutex (no call is using m_fd).
    void CloseLocked()
    {
        if (m_fd >= 0) {
            (void)::close(m_fd);   // nothing to do about a failed close
            m_fd = -1;
        }
        m_isFd.store(false, std::memory_order_relaxed);
        m_rxDropsSeen = 0;      // the kernel counts per socket: a new one starts at 0
        m_rxDropsTaken = 0;
    }

public:
    bool IsOpen() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return (m_fd >= 0) && (m_closing.load(std::memory_order_acquire) == 0u);
    }

    uint8_t MaxFrameLen() const override
    {
        return m_isFd.load(std::memory_order_relaxed) ? CanFrame::FD_MAX_LEN : CanFrame::CLASSIC_MAX_LEN;
    }

    /// @details A full interface queue (`ENOBUFS`, txqueuelen frames waiting)
    /// is waited out, up to DMQ_CAN_TX_TIMEOUT_MS, like the other adapters wait
    /// for a free hardware mailbox: an ISO-TP burst of Consecutive Frames fills it.
    int SendFrame(const CanFrame& frame) override
    {
        const std::lock_guard<std::mutex> sendLock(m_sendMutex);
        int fd = -1;
        bool isFdBus = false;
        bool brs = false;
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            fd = m_fd;
            isFdBus = m_isFd.load(std::memory_order_relaxed);
            brs = m_enableBrs;
        }
        if (fd < 0 || m_closing.load(std::memory_order_acquire) != 0u) {
            return -1;
        }

        const canid_t canId = frame.isExtended
            ? ((frame.id & CAN_EFF_MASK) | CAN_EFF_FLAG)
            : (frame.id & CAN_SFF_MASK);

        if (frame.isFd && isFdBus) {
            if (frame.len > CANFD_MAX_DLEN) {
                return -1;
            }
            struct canfd_frame raw{};
            raw.can_id = canId;
            raw.len = frame.len;
            raw.flags = brs ? CANFD_BRS : 0u;
            if (frame.len > 0u) {
                std::memcpy(raw.data, frame.data, frame.len);
            }
            return WriteFrame(fd, &raw, sizeof(raw));
        }
        if (frame.len > CAN_MAX_DLEN) {
            return -1;
        }
        struct can_frame raw{};
        raw.can_id = canId;
        raw.can_dlc = frame.len;
        if (frame.len > 0u) {
            std::memcpy(raw.data, frame.data, frame.len);
        }
        return WriteFrame(fd, &raw, sizeof(raw));
    }

    int RecvFrame(CanFrame& frame, uint32_t timeoutMs) override
    {
        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        int fd = -1;
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            fd = m_fd;
        }
        if (fd < 0 || m_closing.load(std::memory_order_acquire) != 0u) {
            return -1;
        }

        // One deadline for the call: skipped frames (RTR, error), signals and
        // the Close() check slices must not restart the wait
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        bool first = true;

        for (;;) {
            if (m_closing.load(std::memory_order_acquire) != 0u) {
                return -1;
            }

            int pollTimeout = 0;
            if (timeoutMs > 0u) {
                const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now()).count();
                if (rem <= 0 && !first) {
                    return ITransport::RECEIVE_NO_DATA;
                }
                pollTimeout = (rem <= 0) ? 0
                    : ((rem > static_cast<long long>(RECV_SLICE_MS)) ? static_cast<int>(RECV_SLICE_MS) : static_cast<int>(rem));
            } else if (!first) {
                return ITransport::RECEIVE_NO_DATA;
            }

            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            const int prc = ::poll(&pfd, 1, pollTimeout);
            if (prc < 0) {
                if (errno == EINTR) {
                    continue;   // a signal isn't an attempt: poll again (the deadline still holds)
                }
                return -1;
            }
            first = false;
            if (prc == 0) {
                continue;       // slice over: check Close() and the deadline
            }
            if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                return -1;
            }

            struct canfd_frame raw{};
            // recvmsg(), not read(): the kernel's drop count (SO_RXQ_OVFL)
            // comes as ancillary data. MSG_DONTWAIT: a spurious wakeup must
            // not block past the deadline.
            struct iovec iov{};
            iov.iov_base = &raw;
            iov.iov_len = sizeof(raw);
            alignas(struct cmsghdr) char ctrl[CMSG_SPACE(sizeof(uint32_t))] = {};
            struct msghdr mh{};
            mh.msg_iov = &iov;
            mh.msg_iovlen = 1;
            mh.msg_control = ctrl;
            mh.msg_controllen = sizeof(ctrl);
            const ssize_t n = ::recvmsg(fd, &mh, MSG_DONTWAIT);
            if (n < 0) {
                if (errno == EINTR) {
                    first = true;   // interrupted, not empty: read again, even for a 0 ms poll
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                return -1;
            }
            NoteKernelDrops(mh);

            // Ignore remote transmission requests and kernel error frames
            if ((raw.can_id & (CAN_RTR_FLAG | CAN_ERR_FLAG)) != 0u) {
                continue;
            }

            frame = CanFrame{};
            frame.isExtended = ((raw.can_id & CAN_EFF_FLAG) != 0u);
            frame.id = frame.isExtended ? (raw.can_id & CAN_EFF_MASK) : (raw.can_id & CAN_SFF_MASK);

            if (static_cast<size_t>(n) == sizeof(struct canfd_frame)) {
                frame.isFd = true;
                frame.len = (raw.len <= CanFrame::FD_MAX_LEN) ? raw.len : CanFrame::FD_MAX_LEN;
            } else if (static_cast<size_t>(n) == sizeof(struct can_frame)) {
                frame.isFd = false;
                frame.len = (raw.len <= CanFrame::CLASSIC_MAX_LEN) ? raw.len : CanFrame::CLASSIC_MAX_LEN;
            } else {
                return -1;
            }

            if (frame.len > 0u) {
                std::memcpy(frame.data, raw.data, frame.len);
            }
            return 0;
        }
    }

    /// Frames the kernel dropped on this socket since the last call
    /// (`TRANSPORT_ERR_RX_HW_ERROR`).
    bool TakeFault(CanBusFault& fault) override
    {
        const std::lock_guard<std::mutex> recvLock(m_recvMutex);
        if (m_rxDropsSeen == m_rxDropsTaken) {
            return false;
        }
        fault.code = TRANSPORT_ERR_RX_HW_ERROR;
        fault.count = m_rxDropsSeen - m_rxDropsTaken;   // wrap-safe
        fault.name = "SocketCanBus";
        m_rxDropsTaken = m_rxDropsSeen;
        return true;
    }

private:
    /// Longest RecvFrame() waits in poll() before checking for Close()
    static constexpr uint32_t RECV_SLICE_MS = 50u;

    /// Write one frame; wait out a full interface queue up to DMQ_CAN_TX_TIMEOUT_MS.
    int WriteFrame(int fd, const void* raw, size_t size)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(dmq::CAN_TX_TIMEOUT_MS);
        for (;;) {
            const ssize_t w = ::write(fd, raw, size);
            if (w == static_cast<ssize_t>(size)) {
                return 0;
            }
            if (w >= 0) {
                return -1;   // a raw CAN socket writes whole frames or none
            }
            if (errno == EINTR) {
                continue;
            }
            if ((errno != ENOBUFS && errno != EAGAIN && errno != EWOULDBLOCK) ||
                m_closing.load(std::memory_order_acquire) != 0u ||
                std::chrono::steady_clock::now() >= deadline) {
                return -1;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    /// The kernel's cumulative drop count for this socket, from SO_RXQ_OVFL
    /// ancillary data. RecvFrame() (m_recvMutex held).
    void NoteKernelDrops(struct msghdr& mh)
    {
        for (struct cmsghdr* c = CMSG_FIRSTHDR(&mh); c != nullptr; c = CMSG_NXTHDR(&mh, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SO_RXQ_OVFL)
                continue;
            uint32_t drops = 0;
            std::memcpy(&drops, CMSG_DATA(c), sizeof(drops));
            m_rxDropsSeen = drops;
        }
    }

    mutable std::mutex m_mutex;     ///< m_fd, m_enableBrs
    std::mutex m_sendMutex;         ///< Held across SendFrame(): Close() waits for it
    std::mutex m_recvMutex;         ///< Held across RecvFrame(): Close() waits for it
    int m_fd = -1;
    bool m_enableBrs = false;
    uint32_t m_rxDropsSeen = 0;     ///< Kernel's count at the last read (guarded by m_recvMutex)
    uint32_t m_rxDropsTaken = 0;    ///< Part of it TakeFault() handed out (guarded by m_recvMutex)
    std::atomic<bool> m_isFd{ false };
    /// Open() and Close() calls waiting for or holding the locks: while any
    /// is, RecvFrame() and SendFrame() give way within a slice. A count, not a
    /// flag, so one call finishing doesn't hide another that still waits.
    std::atomic<uint32_t> m_closing{ 0u };

    /// Counts the calling Open()/Close() in m_closing for its lifetime.
    /// Linux only (SocketCAN), so the atomic read-modify-write is fine here.
    struct Closing {
        std::atomic<uint32_t>& count;
        explicit Closing(std::atomic<uint32_t>& c) : count(c) { count.fetch_add(1u, std::memory_order_acq_rel); }  // dmq-allow: atomic-rmw (Linux-only SocketCAN)
        ~Closing() { count.fetch_sub(1u, std::memory_order_acq_rel); }  // dmq-allow: atomic-rmw (Linux-only SocketCAN)
        Closing(const Closing&) = delete;
        Closing& operator=(const Closing&) = delete;
    };
};

} // namespace dmq::transport

#endif // DMQ_SOCKETCAN_BUS_H
