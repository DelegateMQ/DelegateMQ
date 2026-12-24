#ifndef DMQ_SOCKET_TCP_TRANSPORT_H
#define DMQ_SOCKET_TCP_TRANSPORT_H

/// @file SocketTcpTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief The TCP transport shared by the MCU BSD-socket stacks: lwIP
/// (`ArmLwipTcpTransport`) and Zephyr (`ZephyrTcpTransport`).
///
/// @details
/// `SocketTcpTransport<Api>` holds all of the logic: framing, the client table,
/// timeouts, bounded sends, ACKs and locking. `Api` is a small struct of static
/// functions over one stack's socket calls (`lwip_*`, `zsock_*`), so a fix here
/// reaches both transports. Include a stack's own header
/// (`ArmLwipTcpTransport.h`, `ZephyrTcpTransport.h`), not this one: they check
/// the stack's configuration and define `Api`.
///
/// `Api` provides (all static):
/// - `NAME`: the log tag; `Addr`: the IPv4 socket address type
/// - `MakeAddr(addr, port, out)`: nullptr or "" -> INADDR_ANY
/// - `Socket()`, `Bind()`, `Listen()`, `Connect()`, `Accept()`, `Shutdown()`, `Close()`
/// - `SetReuseAddr()`, `SetNoDelay()`, `SetRecvSlice(fd, ms)` (`SO_RCVTIMEO`;
///   false if the stack refused it), and `SetKeepalive(fd)` (nullptr, or the
///   name of the option the stack refused). None of them logs: some run under
///   this class's locks, so the caller logs after releasing them.
/// - `SendNoWait()`, `Recv()`: return bytes, 0 (peer closed) or -1 with `Errno()`
/// - `Poll(fds, revents, n, ms)`: readability of n sockets as `SOCK_POLL_*`
///   flags; > 0 ready, 0 timeout (or EINTR), -1 error
/// - `PollWritable(fd, ms)`: wait up to ms for send room
/// - `Errno()`, `IsWouldBlock(err)`, `IsInterrupted(err)`
///
/// Wire format is byte-for-byte identical to `LinuxTcpTransport`,
/// `Win32TcpTransport` and `NetXTcpTransport` (`[10-byte DmqHeader][payload]`).

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include "delegate-mq/port/transport/common/TransportError.h"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace dmq::transport {

namespace detail {
/// Readiness flags an Api::Poll() reports per socket.
enum : uint8_t
{
    SOCK_POLL_IN  = 0x01,   ///< Readable (data, or a connection to accept)
    SOCK_POLL_HUP = 0x02,   ///< Peer closed
    SOCK_POLL_ERR = 0x04    ///< Error or invalid descriptor
};
} // namespace detail

/// @brief TCP transport, SERVER (multi-client) or CLIENT, over a BSD-socket
/// stack described by `Api` (see the file comment).
template <class Api>
class SocketTcpTransport : public ITransport
{
public:
    enum class Type
    {
        SERVER,
        CLIENT
    };

    static constexpr size_t BUFFER_SIZE = dmq::TCP_BUFFER_SIZE;
    static constexpr size_t MAX_CLIENTS = dmq::TCP_MAX_CLIENTS;

    SocketTcpTransport() : m_sendTransport(this), m_recvTransport(this)
    {
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            m_clients[i] = -1;
        }
    }

    ~SocketTcpTransport()
    {
        Close();
    }

    SocketTcpTransport(const SocketTcpTransport&) = delete;
    SocketTcpTransport& operator=(const SocketTcpTransport&) = delete;

    /// @brief Create a TCP transport in SERVER or CLIENT mode.
    /// @param type SERVER (bind + listen) or CLIENT (connect to remote server).
    /// @param addr IPv4 address string (nullptr or "" allowed for SERVER -> INADDR_ANY).
    /// @param port TCP port number (host byte order).
    /// @return 0 on success, -1 on failure (logged).
    /// @note Replaces the sockets of an earlier `Create()`, closing them under
    ///       the transport's locks: concurrent calls each replace the last one's
    ///       sockets, and none is left open.
    int Create(Type type, const char* addr, uint16_t port)
    {
        // Wakes a Receive() in progress so it releases m_recvMutex
        m_closing.store(true, std::memory_order_release);

        LogNote note;
        int rc = -1;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            // Closed under the locks, not before them: two Create() calls that
            // both closed first would each open a socket, and the second would
            // overwrite (leak) the first's
            CloseLocked();
            rc = CreateLocked(type, addr, port, note);
        }
        note.Emit();     // a log sink may lock or dispatch: never under m_mutex
        return rc;
    }

    /// @brief Close all sockets and unblock any in-progress Receive().
    void Close()
    {
        m_closing.store(true, std::memory_order_release);

        const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        CloseLocked();
    }

    /// @brief Set how long Receive() waits for a frame to start (0 = poll once).
    /// @note Once a frame has started, the rest of it may take up to
    ///       `DMQ_TCP_FRAME_TIMEOUT_MS`, whatever this is set to.
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        m_recvTimeout = (timeout.count() < 0) ? std::chrono::milliseconds(0) : timeout;
    }

    /// @brief Returns true if CLIENT is connected or SERVER has at least one client.
    /// @details A connection whose send failed counts as gone at once (it is
    /// shut down, and closed by the next Receive()).
    bool IsConnected()
    {
        return GetClientCount() > 0u;
    }

    /// @brief Returns number of currently connected peer sockets (0..1 for CLIENT, 0..MAX_CLIENTS for SERVER).
    size_t GetClientCount()
    {
        const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_type == Type::CLIENT) {
            return (m_clientFd >= 0 && !m_clientDead) ? 1u : 0u;
        }
        size_t count = 0;
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] >= 0 && !m_dead[i]) {
                ++count;
            }
        }
        return count;
    }

    /// @brief Failed accept() calls: the stack refused a waiting connection,
    /// e.g. its descriptor table is full (logged; retried after a back-off).
    uint32_t GetAcceptFailureCount() const { return m_acceptFailures.load(std::memory_order_relaxed); }

    /// @brief Send a framed DelegateMQ message over TCP.
    /// @details In SERVER mode, broadcasts to all connected clients.
    /// @return 0 on success; -1 if the frame couldn't be sent: a failed
    /// ByteWriter, a payload over DMQ_TCP_BUFFER_SIZE, a CLIENT not connected,
    /// a SERVER not created (or closed), or a client's send failing (that
    /// connection is then dropped and skipped by later sends).
    /// @note A SERVER with no client connected returns 0: a broadcast to
    /// nobody, as a publisher does. The message is lost, so a RELIABLE sender
    /// (RetryMonitor) sees it time out; check IsConnected() to wait for a peer.
    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        if (os.fail()) {
            return -1;
        }
        if (os.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            DMQ_LOG_ERR(Api::NAME, "payload %u too large for DMQ_TCP_BUFFER_SIZE %u",
                        static_cast<unsigned>(os.size()), static_cast<unsigned>(BUFFER_SIZE));
            return -1;
        }

        SendFailure fail;
        int rc = 0;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_type == Type::CLIENT) {
                if (m_clientDead) {
                    rc = -1;    // already failed; Receive() closes it
                } else {
                    rc = SendToSocketLocked(m_clientFd, os, header, fail);
                    if (rc != 0 && m_clientFd >= 0) {
                        m_clientDead = true;
                    }
                }
            } else if (m_listenFd < 0) {
                rc = -1;        // never created, or closed
            } else {
                for (size_t i = 0; i < MAX_CLIENTS; ++i) {
                    if (m_clients[i] < 0 || m_dead[i]) {
                        continue;
                    }
                    if (SendToSocketLocked(m_clients[i], os, header, fail) != 0) {
                        m_dead[i] = true;   // shut down: Receive() drops it
                        rc = -1;
                    }
                }
            }
        }
        fail.Emit();
        return rc;
    }

    /// @brief Receive one DelegateMQ frame over TCP.
    /// @return 0 on frame received, RECEIVE_NO_DATA (1) on timeout, -1 on error, -2 on disconnect/framing loss.
    /// @details Log lines and error reports from the receive path are queued
    /// under the receive lock and written after it is released, so an error
    /// handler or log sink may use this transport (even Close() it).
    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);

        RecvReports reports;    // on this call's stack; m_reports points at it
        int rc = -1;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> recvLock(m_recvMutex);
            m_reports = &reports;
            rc = ReceiveLocked(is, header);
            m_reports = nullptr;
        }
        reports.Emit();
        return rc;
    }

    void SetTransportMonitor(ITransportMonitor* tm) { m_transportMonitor = tm; }
    void SetSendTransport(ITransport* st) { m_sendTransport = st; }
    void SetRecvTransport(ITransport* rt) { m_recvTransport = rt; }

private:
    /// Receive()'s work; caller holds m_recvMutex.
    int ReceiveLocked(dmq::ByteReader& is, DmqHeader& header)
    {
        if (m_closing.load(std::memory_order_acquire)) {
            return -1;
        }

        Type type = Type::SERVER;
        int clientFd = -1;
        std::chrono::milliseconds timeout = dmq::TCP_RECV_TIMEOUT;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            type = m_type;
            clientFd = m_clientFd;
            timeout = m_recvTimeout;
        }

        if (type == Type::SERVER) {
            return ReceiveServer(is, header, timeout);
        }

        if (clientFd < 0) {
            // Avoid tight spin when a receive loop polls a dropped CLIENT transport
            SleepInterruptible((timeout.count() > 0) ? timeout : std::chrono::milliseconds(10));
            return -1;
        }

        // A send already found the connection dead (and shut it down): don't
        // deliver what it still has buffered, or ACK it into a dead socket
        bool dead = false;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            dead = m_clientDead && m_clientFd == clientFd;
        }
        int result = dead ? -2 : ReceiveClient(clientFd, is, header, timeout);
        if (result == -2) {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_clientFd == clientFd && m_clientFd >= 0) {
                Api::Shutdown(m_clientFd);
                Api::Close(m_clientFd);
                m_clientFd = -1;
                m_clientDead = false;
            }
        }
        return result;
    }

    static constexpr int POLL_SLICE_MS = 10;
    /// After a failed accept() the waiting connection stays queued, so the
    /// listen socket stays readable: wait this long before trying again
    /// (local back-off, not a tunable timeout).
    static constexpr int ACCEPT_RETRY_MS = 100;

    /// One log line, formatted under a lock and written after it's released.
    struct LogNote
    {
        int level = 0;          // 0: none, 1: info, 2: warning, 3: error
        char text[96] = {};

        void Set(int lvl, const char* fmt, ...)
        {
            level = lvl;
            va_list args;
            va_start(args, fmt);
            (void)std::vsnprintf(text, sizeof(text), fmt, args);
            va_end(args);
        }
        void Emit() const
        {
            if (level == 1) { DMQ_LOG_INF(Api::NAME, "%s", text); }
            else if (level == 2) { DMQ_LOG_WRN(Api::NAME, "%s", text); }
            else if (level == 3) { DMQ_LOG_ERR(Api::NAME, "%s", text); }
        }
    };

    /// Why a frame couldn't be written (WriteAll()), logged after m_mutex is
    /// released. A broadcast keeps the first failure and counts the rest.
    struct SendFailure
    {
        enum Kind { NONE, STALLED, FAILED } kind = NONE;
        int err = 0;
        size_t done = 0;
        size_t len = 0;
        unsigned count = 0;

        void Record(Kind k, int e, size_t d, size_t l)
        {
            if (count++ == 0) {
                kind = k;
                err = e;
                done = d;
                len = l;
            }
        }
        /// @param what "send", or "ACK send" for an ACK written by Receive()
        void Emit(const char* what = "send") const
        {
            if (kind == STALLED) {
                DMQ_LOG_WRN(Api::NAME, "%s stalled (%u of %u bytes in %u ms), dropping connection%s", what,
                            static_cast<unsigned>(done), static_cast<unsigned>(len),
                            static_cast<unsigned>(dmq::TCP_SEND_TIMEOUT.count()),
                            (count > 1) ? " (and other clients)" : "");
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_SEND_STALLED, static_cast<int>(count), 0, 0, Api::NAME);
            } else if (kind == FAILED) {
                DMQ_LOG_WRN(Api::NAME, "%s error %d, dropping connection%s", what, err,
                            (count > 1) ? " (and other clients)" : "");
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_SEND_FAILED, err, 0, 0, Api::NAME);
            }
        }
    };

    /// What one Receive() found to log and report, recorded under m_recvMutex
    /// and written by Receive() once it is released (an error handler or log
    /// sink may use this transport). One field per kind of event, counted, so
    /// nothing is ever dropped; each kind is logged and reported once per call.
    /// Lives on Receive()'s stack (about 100 bytes).
    struct RecvReports
    {
        int pollErr = 0;                ///< poll() failed (first of a run); pollFailed set
        bool pollFailed = false;
        bool listenError = false;       ///< Listen socket in error (first of a run)
        uint16_t acceptFails = 0;       ///< accept() failures this call
        int acceptErr = 0;              ///< The last one's error
        uint32_t acceptLogN = 0;        ///< Total failures when one was due a log line (1st, every 100th)
        uint16_t rcvtimeoRefused = 0;   ///< Connections rejected: SO_RCVTIMEO refused
        int rcvtimeoErr = 0;
        const char* keepaliveRefused = nullptr;   ///< Option refused on an accepted connection
        int keepaliveErr = 0;
        uint16_t accepted = 0;          ///< Clients accepted; acceptedSlot the last one's slot
        int acceptedSlot = -1;
        uint16_t rejectedFull = 0;      ///< Rejected: every slot in use
        uint16_t disconnected = 0;      ///< Clients dropped (closed, bad stream); disconnectedSlot the last
        int disconnectedSlot = -1;
        uint16_t reaped = 0;            ///< Dead connections (failed send) closed
        uint16_t badHeader = 0;
        uint16_t tooLarge = 0;          ///< Frames over BUFFER_SIZE; tooLargeLen the last one's length
        unsigned tooLargeLen = 0;
        uint16_t stalled = 0;           ///< Frames that stalled; stalledGot/stalledLen the last one
        unsigned stalledGot = 0;
        unsigned stalledLen = 0;
        uint16_t recvErrors = 0;        ///< recv() errors; recvErr the last one
        int recvErr = 0;
        SendFailure ack;                ///< A failed ACK

        void Emit() const
        {
            if (pollFailed) {
                DMQ_LOG_ERR(Api::NAME, "poll failed (%d): Receive() fails until it recovers", pollErr);
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_RECV_FAILED, pollErr, 0, 0, Api::NAME);
            }
            if (listenError) {
                DMQ_LOG_ERR(Api::NAME, "listen socket in error: accepting no connections, retrying every %d ms",
                            ACCEPT_RETRY_MS);
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_ACCEPT_FAILED, 0, 0, 0, Api::NAME);
            }
            if (acceptFails > 0) {
                if (acceptLogN > 0) {
                    DMQ_LOG_WRN(Api::NAME, "accept failed (%d), retrying every %d ms (%u failures; descriptor table full?)",
                                acceptErr, ACCEPT_RETRY_MS, static_cast<unsigned>(acceptLogN));
                }
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_ACCEPT_FAILED, acceptErr, 0, 0, Api::NAME);
            }
            if (rcvtimeoRefused > 0) {
                DMQ_LOG_ERR(Api::NAME, "SO_RCVTIMEO refused (%d), rejected %u connection(s): check the stack's receive-timeout option",
                            rcvtimeoErr, static_cast<unsigned>(rcvtimeoRefused));
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_CLIENT_REJECTED, rcvtimeoErr, 0, 0, Api::NAME);
            }
            if (keepaliveRefused) {
                DMQ_LOG_WRN(Api::NAME, "client accepted, but %s refused (%d): a dead peer goes unnoticed",
                            keepaliveRefused, keepaliveErr);
            }
            if (accepted > 0) {
                DMQ_LOG_INF(Api::NAME, "accepted client connection (slot %d%s)", acceptedSlot,
                            (accepted > 1) ? ", and others" : "");
            }
            if (rejectedFull > 0) {
                DMQ_LOG_WRN(Api::NAME, "max clients (%u) reached, rejected %u connection(s)",
                            static_cast<unsigned>(MAX_CLIENTS), static_cast<unsigned>(rejectedFull));
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_CLIENT_REJECTED, 0, 0, 0, Api::NAME);
            }
            if (reaped > 0) {
                DMQ_LOG_WRN(Api::NAME, "closed %u connection(s) a send found dead", static_cast<unsigned>(reaped));
            }
            if (badHeader > 0) {
                DMQ_LOG_WRN(Api::NAME, "invalid frame header, dropping connection");
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_BAD_FRAME, 0, 0, 0, Api::NAME);
            }
            if (tooLarge > 0) {
                DMQ_LOG_WRN(Api::NAME, "frame payload %u exceeds DMQ_TCP_BUFFER_SIZE %u, dropping connection",
                            tooLargeLen, static_cast<unsigned>(BUFFER_SIZE));
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_BAD_FRAME, static_cast<int>(tooLargeLen), 0, 0, Api::NAME);
            }
            if (stalled > 0) {
                DMQ_LOG_WRN(Api::NAME, "frame stalled (%u of %u bytes in %u ms), dropping connection",
                            stalledGot, stalledLen, static_cast<unsigned>(dmq::TCP_FRAME_TIMEOUT.count()));
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_FRAME_STALLED, static_cast<int>(stalledGot), 0, 0, Api::NAME);
            }
            if (recvErrors > 0) {
                DMQ_LOG_WRN(Api::NAME, "recv error %d, dropping connection", recvErr);
                dmq::ReportError(dmq::ErrorSource::TRANSPORT, TRANSPORT_ERR_RECV_FAILED, recvErr, 0, 0, Api::NAME);
            }
            if (disconnected > 0) {
                DMQ_LOG_WRN(Api::NAME, "client disconnected (slot %d%s)", disconnectedSlot,
                            (disconnected > 1) ? ", and others" : "");
            }
            ack.Emit("ACK send");
        }
    };

    /// Closes every socket and clears the per-connection state.
    /// Caller holds m_recvMutex then m_mutex, and has set m_closing.
    void CloseLocked()
    {
        if (m_clientFd >= 0) {
            Api::Shutdown(m_clientFd);
            Api::Close(m_clientFd);
            m_clientFd = -1;
        }
        m_clientDead = false;

        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] >= 0) {
                Api::Shutdown(m_clients[i]);
                Api::Close(m_clients[i]);
                m_clients[i] = -1;
            }
            m_dead[i] = false;
        }

        if (m_listenFd >= 0) {
            Api::Close(m_listenFd);
            m_listenFd = -1;
        }
        m_acceptBackoff = false;

        m_closing.store(false, std::memory_order_release);
    }

    /// Caller holds m_recvMutex then m_mutex, after CloseLocked().
    int CreateLocked(Type type, const char* addr, uint16_t port, LogNote& note)
    {
        m_closing.store(false, std::memory_order_release);

        if ((addr == nullptr || addr[0] == '\0') && type != Type::SERVER) {
            note.Set(3, "CLIENT needs a server address");
            return -1;
        }
        typename Api::Addr sa{};
        if (!Api::MakeAddr(addr, port, sa)) {
            note.Set(3, "invalid IP address: %s", addr ? addr : "");
            return -1;
        }

        if (type == Type::SERVER) {
            const int fd = Api::Socket();
            if (fd < 0) {
                note.Set(3, "socket failed (%d)", Api::Errno());
                return -1;
            }
            Api::SetReuseAddr(fd);
            if (Api::Bind(fd, sa) < 0) {
                note.Set(3, "bind failed (%d)", Api::Errno());
                Api::Close(fd);
                return -1;
            }
            if (Api::Listen(fd, static_cast<int>(MAX_CLIENTS)) < 0) {
                note.Set(3, "listen failed (%d)", Api::Errno());
                Api::Close(fd);
                return -1;
            }
            m_type = type;
            m_listenFd = fd;
            m_roundRobin = 0;
            m_acceptBackoff = false;
            m_pollErrLatched = false;
            m_listenErrLatched = false;
            note.Set(1, "server listening on %u", static_cast<unsigned>(port));
            return 0;
        }

        if (type == Type::CLIENT) {
            const int fd = Api::Socket();
            if (fd < 0) {
                note.Set(3, "socket failed (%d)", Api::Errno());
                return -1;
            }
            Api::SetNoDelay(fd);
            if (Api::Connect(fd, sa) < 0) {
                note.Set(3, "connect to %s:%u failed (%d)", addr, static_cast<unsigned>(port), Api::Errno());
                Api::Close(fd);
                return -1;
            }
            // Without the receive slice a recv() blocks with no bound, and
            // neither Close() nor the frame deadline could end it
            if (!Api::SetRecvSlice(fd, POLL_SLICE_MS)) {
                note.Set(3, "SO_RCVTIMEO refused (%d): check the stack's receive-timeout option", Api::Errno());
                Api::Shutdown(fd);
                Api::Close(fd);
                return -1;
            }
            // Asked for with DMQ_TCP_KEEPALIVE_IDLE_S: without it a dead peer goes
            // unnoticed, so a refusal is a warning (the connection still works)
            const char* keepaliveRefused = Api::SetKeepalive(fd);
            m_type = type;
            m_clientFd = fd;
            m_clientDead = false;
            m_pollErrLatched = false;
            if (keepaliveRefused)
                note.Set(2, "client connected to %s:%u; %s refused (%d): dead peer undetected",
                         addr, static_cast<unsigned>(port), keepaliveRefused, Api::Errno());
            else
                note.Set(1, "client connected to %s:%u", addr, static_cast<unsigned>(port));
            return 0;
        }

        return -1;
    }

    /// A poll that fails, or a listen socket in error, fails again at once on
    /// every call: report it once per run (the receive thread only), and
    /// sleep out a slice so the caller's receive loop can't spin.
    /// @return -1, for the caller to return
    int PollFailed(int err)
    {
        if (!m_pollErrLatched) {
            m_pollErrLatched = true;
            m_reports->pollFailed = true;
            m_reports->pollErr = err;
        }
        SleepInterruptible(std::chrono::milliseconds(POLL_SLICE_MS));
        return -1;
    }

    void SleepInterruptible(std::chrono::milliseconds dur)
    {
        auto remaining = dur.count();
        while (remaining > 0 && !m_closing.load(std::memory_order_acquire)) {
            const auto step = (remaining > POLL_SLICE_MS) ? POLL_SLICE_MS : remaining;
            dmq::ThisThread::sleep_for(std::chrono::milliseconds(step));
            remaining -= step;
        }
    }

    /// Caller holds m_mutex (m_sendBuffer, and frames must not interleave).
    int SendToSocketLocked(int fd, const dmq::ByteWriter& os, const DmqHeader& header, SendFailure& fail)
    {
        if (fd < 0) {
            return -1;
        }

        const uint16_t payloadLen = static_cast<uint16_t>(os.size());

        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);
        wireHeader.Encode(m_sendBuffer);

        if (payloadLen > 0) {
            std::memcpy(m_sendBuffer + DmqHeader::HEADER_SIZE, os.data(), payloadLen);
        }

        const size_t totalSize = DmqHeader::HEADER_SIZE + payloadLen;
        return WriteAll(fd, m_sendBuffer, totalSize, fail) ? 0 : -1;
    }

    /// Whole receive slice for this pass: up to POLL_SLICE_MS, within deadline.
    /// @return false when the deadline has passed.
    static bool SliceFor(std::chrono::milliseconds timeout, dmq::Clock::time_point deadline, int& sliceMs)
    {
        sliceMs = 0;
        if (timeout.count() > 0) {
            const auto now = dmq::Clock::now();
            if (now >= deadline) {
                return false;
            }
            const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            sliceMs = static_cast<int>((remMs > POLL_SLICE_MS) ? POLL_SLICE_MS : (remMs > 0 ? remMs : 1));
        }
        return true;
    }

    int ReceiveClient(int fd, dmq::ByteReader& is, DmqHeader& header, std::chrono::milliseconds timeout)
    {
        const auto deadline = dmq::Clock::now() + timeout;

        for (;;) {
            if (m_closing.load(std::memory_order_acquire)) {
                return -1;
            }

            int sliceMs = 0;
            if (!SliceFor(timeout, deadline, sliceMs)) {
                return RECEIVE_NO_DATA;
            }

            uint8_t rev = 0;
            const int ready = Api::Poll(&fd, &rev, 1, sliceMs);
            if (ready < 0) {
                return PollFailed(Api::Errno());
            }
            m_pollErrLatched = false;
            if (ready > 0) {
                if ((rev & detail::SOCK_POLL_ERR) != 0) {
                    return -2;
                }
                if ((rev & (detail::SOCK_POLL_IN | detail::SOCK_POLL_HUP)) != 0) {
                    return ReceiveSocketFrame(fd, is, header);
                }
            }
            if (timeout.count() <= 0) {
                return RECEIVE_NO_DATA;
            }
        }
    }

    int ReceiveServer(dmq::ByteReader& is, DmqHeader& header, std::chrono::milliseconds timeout)
    {
        int listenFd = -1;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            listenFd = m_listenFd;
        }
        if (listenFd < 0) {
            return -1;
        }

        const auto deadline = dmq::Clock::now() + timeout;

        for (;;) {
            if (m_closing.load(std::memory_order_acquire)) {
                return -1;
            }

            // The listen socket, unless backing off after a failed accept(),
            // then a snapshot of the clients (not holding m_mutex across poll)
            int fds[1 + MAX_CLIENTS];
            uint8_t revents[1 + MAX_CLIENTS] = {};
            size_t count = 0;
            const bool pollListen = !m_acceptBackoff || dmq::Clock::now() >= m_acceptRetryAt;
            if (pollListen) {
                m_acceptBackoff = false;
                fds[count++] = listenFd;
            }
            const size_t firstClient = count;
            {
                const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_listenFd < 0) {
                    return -1;
                }
                // Close connections a send found dead (already shut down): their
                // slots are free for new clients, and what they still have
                // buffered isn't delivered or ACKed into a dead socket. No
                // Poll()/Recv() is using them: this thread is the only reader.
                for (size_t i = 0; i < MAX_CLIENTS; ++i) {
                    if (m_clients[i] >= 0 && m_dead[i]) {
                        Api::Close(m_clients[i]);
                        m_clients[i] = -1;
                        m_dead[i] = false;
                        ++m_reports->reaped;
                    }
                }
                for (size_t i = 0; i < MAX_CLIENTS; ++i) {
                    if (m_clients[i] >= 0) {
                        fds[count++] = m_clients[i];
                    }
                }
            }
            const size_t clientCount = count - firstClient;

            int sliceMs = 0;
            if (!SliceFor(timeout, deadline, sliceMs)) {
                return RECEIVE_NO_DATA;
            }

            int ready = 0;
            if (count > 0) {
                ready = Api::Poll(fds, revents, count, sliceMs);
                if (ready < 0) {
                    return PollFailed(Api::Errno());
                }
                m_pollErrLatched = false;
                // A listen socket in error is never readable, so a poll on it
                // returns at once and the loop would spin until the deadline:
                // back off from it as after a failed accept(), reported once
                // per run, and keep serving the connected clients
                if (pollListen) {
                    if ((revents[0] & (detail::SOCK_POLL_ERR | detail::SOCK_POLL_HUP)) != 0) {
                        revents[0] = 0;
                        m_acceptBackoff = true;
                        m_acceptRetryAt = dmq::Clock::now() + std::chrono::milliseconds(ACCEPT_RETRY_MS);
                        if (!m_listenErrLatched) {
                            m_listenErrLatched = true;
                            m_reports->listenError = true;
                        }
                        if (clientCount == 0) {
                            // Nothing else to wait on: sleep out the slice
                            SleepInterruptible(std::chrono::milliseconds(sliceMs > 0 ? sliceMs : 1));
                        }
                    } else {
                        m_listenErrLatched = false;
                    }
                }
            } else {
                SleepInterruptible(std::chrono::milliseconds(sliceMs > 0 ? sliceMs : 1));
            }

            if (ready > 0) {
                if (pollListen && (revents[0] & detail::SOCK_POLL_IN) != 0) {
                    AcceptClient(listenFd);
                }

                // Fair round-robin over the clients that are ready
                int readyFd = -1;
                bool readyErr = false;
                if (clientCount > 0) {
                    const size_t start = m_roundRobin % clientCount;
                    for (size_t offset = 0; offset < clientCount; ++offset) {
                        const size_t idx = (start + offset) % clientCount;
                        const uint8_t rev = revents[firstClient + idx];
                        if (rev != 0) {
                            readyFd = fds[firstClient + idx];
                            readyErr = (rev & detail::SOCK_POLL_ERR) != 0;
                            m_roundRobin = (idx + 1) % clientCount;
                            break;
                        }
                    }
                }

                if (readyFd >= 0) {
                    const int result = readyErr ? -2 : ReceiveSocketFrame(readyFd, is, header);
                    if (result == -2) {
                        DropServerClient(readyFd);
                        // Keep waiting within the timeout for another client or message
                        if (timeout.count() <= 0) {
                            return RECEIVE_NO_DATA;
                        }
                        continue;
                    }
                    return result;
                }
            }

            if (timeout.count() <= 0) {
                return RECEIVE_NO_DATA;
            }
        }
    }

    /// Under m_recvMutex (the receive thread).
    void AcceptClient(int listenFd)
    {
        const int client = Api::Accept(listenFd);
        if (client < 0) {
            const int err = Api::Errno();
            if (Api::IsWouldBlock(err) || Api::IsInterrupted(err)) {
                return;
            }
            // E.g. the stack's descriptor table is full (Zephyr
            // CONFIG_ZVFS_OPEN_MAX, lwIP MEMP_NUM_NETCONN). The connection
            // stays queued, so the listen socket stays readable: back off
            // instead of polling it again at once (a busy loop).
            m_acceptBackoff = true;
            m_acceptRetryAt = dmq::Clock::now() + std::chrono::milliseconds(ACCEPT_RETRY_MS);
            const uint32_t n = m_acceptFailures.load(std::memory_order_relaxed) + 1u;
            m_acceptFailures.store(n, std::memory_order_relaxed);   // only this thread writes it
            // Reported once per Receive() that sees failures (the back-off
            // limits how often), logged on the first and every 100th
            ++m_reports->acceptFails;
            m_reports->acceptErr = err;
            if (n == 1u || n % 100u == 0u) {
                m_reports->acceptLogN = n;
            }
            return;
        }

        Api::SetNoDelay(client);
        if (!Api::SetRecvSlice(client, POLL_SLICE_MS)) {
            const int err = Api::Errno();
            Api::Shutdown(client);
            Api::Close(client);
            ++m_reports->rcvtimeoRefused;
            m_reports->rcvtimeoErr = err;
            return;
        }
        // The connection still works
        if (const char* keepaliveRefused = Api::SetKeepalive(client)) {
            m_reports->keepaliveRefused = keepaliveRefused;
            m_reports->keepaliveErr = Api::Errno();
        }

        int slot = -1;
        bool closing = false;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            if (m_listenFd < 0 || m_closing.load(std::memory_order_acquire)) {
                closing = true;
            } else {
                for (size_t i = 0; i < MAX_CLIENTS; ++i) {
                    if (m_clients[i] < 0) {
                        m_clients[i] = client;
                        m_dead[i] = false;
                        slot = static_cast<int>(i);
                        break;
                    }
                }
            }
        }

        if (slot >= 0) {
            ++m_reports->accepted;
            m_reports->acceptedSlot = slot;
            return;
        }
        Api::Close(client);
        if (!closing) {
            ++m_reports->rejectedFull;
        }
    }

    void DropServerClient(int fd)
    {
        int slot = -1;
        {
            const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
            for (size_t i = 0; i < MAX_CLIENTS; ++i) {
                if (m_clients[i] == fd) {
                    Api::Shutdown(fd);
                    Api::Close(fd);
                    m_clients[i] = -1;
                    m_dead[i] = false;
                    slot = static_cast<int>(i);
                    break;
                }
            }
        }
        if (slot >= 0) {
            ++m_reports->disconnected;
            m_reports->disconnectedSlot = slot;
        }
    }

    int ReceiveSocketFrame(int fd, dmq::ByteReader& is, DmqHeader& header)
    {
        if (fd < 0) {
            return -1;
        }

        // The whole frame, once started, must arrive within DMQ_TCP_FRAME_TIMEOUT_MS
        const auto deadline = dmq::Clock::now() + dmq::TCP_FRAME_TIMEOUT;

        // 1. Read exact 10-byte DmqHeader
        char headerBuf[DmqHeader::HEADER_SIZE];
        if (!ReadExact(fd, headerBuf, DmqHeader::HEADER_SIZE, deadline)) {
            return -2;
        }

        header.Decode(headerBuf);
        if (!header.IsValid()) {
            ++m_reports->badHeader;
            return -2;
        }

        // 2. Read exact payload
        const uint16_t payloadSize = header.GetLength();
        if (payloadSize > 0) {
            if (payloadSize > BUFFER_SIZE) {
                ++m_reports->tooLarge;
                m_reports->tooLargeLen = payloadSize;
                return -2;
            }
            if (!ReadExact(fd, m_recvBuffer, payloadSize, deadline)) {
                return -2;
            }
            is.assign(m_recvBuffer, payloadSize);
        }

        // 3. ACK step (common/TransportAck.h): write ACK back on this peer's socket
        if (!HandleAck(header, m_transportMonitor) && m_sendTransport) {
            char ackBuf[DmqHeader::HEADER_SIZE];
            EncodeAck(header.GetSeqNum(), ackBuf);
            SendFailure fail;
            {
                const dmq::LockGuard<dmq::RecursiveMutex> lock(m_mutex);
                if (!WriteAll(fd, ackBuf, DmqHeader::HEADER_SIZE, fail)) {
                    MarkDeadLocked(fd);     // recorded in fail, reported by Receive()
                }
            }
            if (fail.kind != SendFailure::NONE) {
                m_reports->ack = fail;      // written by Receive() once unlocked
            }
        }

        return 0;
    }

    /// The connection on fd failed a send and is shut down: skipped by later
    /// sends and not counted as connected. Caller holds m_mutex.
    void MarkDeadLocked(int fd)
    {
        if (m_type == Type::CLIENT) {
            if (fd == m_clientFd) {
                m_clientDead = true;
            }
            return;
        }
        for (size_t i = 0; i < MAX_CLIENTS; ++i) {
            if (m_clients[i] == fd) {
                m_dead[i] = true;
                return;
            }
        }
    }

    /// @brief Write a whole frame within DMQ_TCP_SEND_TIMEOUT_MS: non-blocking
    /// sends, waiting for room in 10 ms poll slices so Close() is seen promptly.
    /// Caller holds m_mutex; a failure is recorded in fail for the caller to
    /// log after releasing it.
    /// @return false if the frame couldn't be written. The connection is then
    /// shut down (not closed: Receive() sees the EOF and cleans up, so a
    /// reused descriptor number can't be closed by mistake), since a partly
    /// written frame leaves the stream unrecoverable.
    bool WriteAll(int fd, const char* buf, size_t len, SendFailure& fail)
    {
        const auto deadline = dmq::Clock::now() + dmq::TCP_SEND_TIMEOUT;
        size_t total = 0;
        while (total < len) {
            if (m_closing.load(std::memory_order_acquire)) {
                return false;
            }
            const ptrdiff_t w = Api::SendNoWait(fd, buf + total, len - total);
            if (w > 0) {
                total += static_cast<size_t>(w);
                continue;
            }
            const int err = Api::Errno();
            if (w < 0 && Api::IsInterrupted(err)) {
                continue;
            }
            if (w < 0 && Api::IsWouldBlock(err)) {
                if (dmq::Clock::now() < deadline) {
                    Api::PollWritable(fd, POLL_SLICE_MS);
                    continue;
                }
                fail.Record(SendFailure::STALLED, 0, total, len);
            } else {
                fail.Record(SendFailure::FAILED, err, total, len);
            }
            Api::Shutdown(fd);
            return false;
        }
        return true;
    }

    /// @brief Read exactly `len` bytes of a frame by `deadline`, one poll slice
    /// per recv() so Close() is seen promptly. Under m_recvMutex: failures are
    /// queued for Receive() to report.
    /// @return false on Close(), the peer closing, a socket error, or the deadline.
    bool ReadExact(int fd, char* buf, size_t len, dmq::Clock::time_point deadline)
    {
        size_t total = 0;
        while (total < len) {
            if (m_closing.load(std::memory_order_acquire)) {
                return false;
            }
            const ptrdiff_t r = Api::Recv(fd, buf + total, len - total);
            if (r > 0) {
                total += static_cast<size_t>(r);
                continue;
            }
            if (r == 0) {
                return false;   // peer closed (the caller logs the disconnect)
            }
            const int err = Api::Errno();
            if (Api::IsInterrupted(err)) {
                continue;
            }
            if (Api::IsWouldBlock(err)) {
                if (dmq::Clock::now() < deadline) {
                    continue;   // one slice with no data: keep waiting
                }
                ++m_reports->stalled;
                m_reports->stalledGot = static_cast<unsigned>(total);
                m_reports->stalledLen = static_cast<unsigned>(len);
                return false;
            }
            ++m_reports->recvErrors;
            m_reports->recvErr = err;
            return false;
        }
        return true;
    }

    int m_listenFd = -1;
    int m_clientFd = -1;
    int m_clients[MAX_CLIENTS];
    /// A send to that connection failed (it is shut down): skipped by Send(),
    /// not counted by GetClientCount(), until Receive() closes it. Under m_mutex.
    bool m_dead[MAX_CLIENTS] = {};
    bool m_clientDead = false;          ///< The same for CLIENT's m_clientFd
    size_t m_roundRobin = 0;            ///< Under m_recvMutex
    bool m_pollErrLatched = false;      ///< Poll failure reported; under m_recvMutex
    bool m_listenErrLatched = false;    ///< Listen socket error reported; under m_recvMutex
    /// The running Receive()'s record (on its stack), or nullptr; under m_recvMutex
    RecvReports* m_reports = nullptr;

    // Accept back-off, under m_recvMutex (the receive thread)
    bool m_acceptBackoff = false;
    dmq::Clock::time_point m_acceptRetryAt{};
    std::atomic<uint32_t> m_acceptFailures{ 0 };

    char m_recvBuffer[BUFFER_SIZE] = { 0 };
    char m_sendBuffer[BUFFER_SIZE] = { 0 };

    std::chrono::milliseconds m_recvTimeout{ dmq::TCP_RECV_TIMEOUT };
    Type m_type = Type::SERVER;
    std::atomic<bool> m_closing{ false };

    ITransport* m_sendTransport = nullptr;
    ITransport* m_recvTransport = nullptr;
    ITransportMonitor* m_transportMonitor = nullptr;

    dmq::RecursiveMutex m_mutex;      ///< Socket setup, client table, and Send() serialization
    dmq::RecursiveMutex m_recvMutex;  ///< Held by Receive(); lock order: m_recvMutex -> m_mutex
};

} // namespace dmq::transport

#endif // DMQ_SOCKET_TCP_TRANSPORT_H
