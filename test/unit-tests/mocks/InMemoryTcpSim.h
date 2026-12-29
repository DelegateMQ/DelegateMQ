#ifndef DMQ_TEST_IN_MEMORY_TCP_SIM_H
#define DMQ_TEST_IN_MEMORY_TCP_SIM_H

/// @file InMemoryTcpSim.h
/// @brief Zero-hardware in-memory TCP socket simulator for unit-testing
/// ArmLwipTcpTransport and ZephyrTcpTransport without real OS sockets or ports.
/// Supports listen/accept/connect, bidirectional byte streams, optional
/// fault injection (max bytes per send/recv to test fragmentation & short writes),
/// poll() wakeups, and shutdown/close.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace dmq_tcp_sim {

struct SocketEntry {
    int fd = -1;
    bool open = false;
    bool listening = false;
    uint16_t boundPort = 0;
    int peerFd = -1;
    bool peerClosed = false;
    bool shutDown = false;
    int recvTimeoutMs = 100;
    std::deque<uint8_t> rxBuf;
    std::deque<int> acceptQueue;
};

class Simulator {
public:
    static Simulator& Instance() {
        static Simulator sim;
        return sim;
    }

    void Reset() {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_sockets.clear();
        m_portToListenFd.clear();
        m_nextFd = 10;
        m_maxSendChunk = 0; // 0 = unlimited
        m_maxRecvChunk = 0; // 0 = unlimited
        m_sendCapacity = 0; // 0 = unlimited
        m_acceptError = 0;
        m_acceptCalls = 0;
        m_rcvTimeoFails = false;
        m_pollError = 0;
        m_listenError = false;
        m_pollCalls = 0;
    }

    /// Sockets created and not closed yet (a leaked descriptor shows here)
    int GetOpenCount() {
        std::lock_guard<std::mutex> lock(m_mtx);
        int n = 0;
        for (const auto& kv : m_sockets)
            n += kv.second->open ? 1 : 0;
        return n;
    }

    /// Poll() calls since Reset() (a receive loop that spins shows here)
    int GetPollCalls() {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_pollCalls;
    }

    /// Nonzero: Poll() fails at once with this errno (-1)
    void SetPollError(int err) {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_pollError = err;
        m_cv.notify_all();
    }
    /// true: Poll() reports every listening socket in error (POLLNVAL)
    void SetListenError(bool on) {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_listenError = on;
        m_cv.notify_all();
    }
    int PollError() {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_pollError;
    }

    /// Nonzero: Accept() fails with this errno and leaves the connection
    /// queued (e.g. ENFILE: the stack's descriptor table is full)
    void SetAcceptError(int err) {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_acceptError = err;
    }
    int GetAcceptCalls() {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_acceptCalls;
    }

    /// true: setsockopt(SO_RCVTIMEO) fails (a stack built without it)
    void SetRcvTimeoFails(bool fails) {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_rcvTimeoFails = fails;
    }
    bool RcvTimeoFails() {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_rcvTimeoFails;
    }

    /// Bytes a peer's receive buffer holds before a non-blocking send gets
    /// EAGAIN (a peer that stops reading fills up). 0 = unlimited.
    void SetSendCapacity(size_t bytes) {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_sendCapacity = bytes;
        m_cv.notify_all();
    }

    void SetChunkLimits(size_t maxSend, size_t maxRecv) {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_maxSendChunk = maxSend;
        m_maxRecvChunk = maxRecv;
    }

    int Socket() {
        std::lock_guard<std::mutex> lock(m_mtx);
        int fd = m_nextFd++;
        auto entry = std::make_shared<SocketEntry>();
        entry->fd = fd;
        entry->open = true;
        m_sockets[fd] = entry;
        return fd;
    }

    int Bind(int fd, uint16_t port) {
        std::lock_guard<std::mutex> lock(m_mtx);
        auto it = m_sockets.find(fd);
        if (it == m_sockets.end() || !it->second->open) return -1;
        if (port != 0 && m_portToListenFd.count(port)) return -1;
        it->second->boundPort = port;
        return 0;
    }

    int Listen(int fd) {
        std::lock_guard<std::mutex> lock(m_mtx);
        auto it = m_sockets.find(fd);
        if (it == m_sockets.end() || !it->second->open) return -1;
        it->second->listening = true;
        m_portToListenFd[it->second->boundPort] = fd;
        return 0;
    }

    int Connect(int clientFd, uint16_t port) {
        std::lock_guard<std::mutex> lock(m_mtx);
        auto cit = m_sockets.find(clientFd);
        auto pit = m_portToListenFd.find(port);
        if (cit == m_sockets.end() || pit == m_portToListenFd.end()) return -1;
        auto lit = m_sockets.find(pit->second);
        if (lit == m_sockets.end() || !lit->second->listening) return -1;

        int serverSideFd = m_nextFd++;
        auto sEntry = std::make_shared<SocketEntry>();
        sEntry->fd = serverSideFd;
        sEntry->open = true;
        sEntry->peerFd = clientFd;
        m_sockets[serverSideFd] = sEntry;

        cit->second->peerFd = serverSideFd;
        lit->second->acceptQueue.push_back(serverSideFd);
        m_cv.notify_all();
        return 0;
    }

    int Accept(int listenFd) {
        std::unique_lock<std::mutex> lock(m_mtx);
        ++m_acceptCalls;
        auto it = m_sockets.find(listenFd);
        if (it == m_sockets.end() || !it->second->listening) return -1;
        if (it->second->acceptQueue.empty()) { errno = EAGAIN; return -1; }
        if (m_acceptError != 0) { errno = m_acceptError; return -1; }
        int cfd = it->second->acceptQueue.front();
        it->second->acceptQueue.pop_front();
        return cfd;
    }

    void SetRecvTimeout(int fd, int ms) {
        std::lock_guard<std::mutex> lock(m_mtx);
        auto it = m_sockets.find(fd);
        if (it != m_sockets.end()) {
            it->second->recvTimeoutMs = ms;
        }
    }

    /// @param dontWait MSG_DONTWAIT: with a send capacity set, a full peer
    ///        buffer returns -1 / EAGAIN (a blocking send ignores the capacity).
    ptrdiff_t Send(int fd, const void* buf, size_t len, bool dontWait = false) {
        std::lock_guard<std::mutex> lock(m_mtx);
        auto it = m_sockets.find(fd);
        if (it == m_sockets.end() || !it->second->open || it->second->shutDown) { errno = EPIPE; return -1; }
        if (it->second->peerFd < 0 || it->second->peerClosed) { errno = EPIPE; return -1; }
        auto pit = m_sockets.find(it->second->peerFd);
        if (pit == m_sockets.end() || !pit->second->open || pit->second->shutDown) { errno = EPIPE; return -1; }

        size_t toWrite = len;
        if (m_maxSendChunk > 0 && toWrite > m_maxSendChunk) {
            toWrite = m_maxSendChunk;
        }
        if (dontWait && m_sendCapacity > 0) {
            const size_t used = pit->second->rxBuf.size();
            const size_t room = (used >= m_sendCapacity) ? 0u : (m_sendCapacity - used);
            if (room == 0) {
                errno = EAGAIN;
                return -1;
            }
            toWrite = (std::min)(toWrite, room);
        }
        const auto* bytes = static_cast<const uint8_t*>(buf);
        pit->second->rxBuf.insert(pit->second->rxBuf.end(), bytes, bytes + toWrite);
        m_cv.notify_all();
        return static_cast<ptrdiff_t>(toWrite);
    }

    /// Inject raw bytes directly into a peer's rx buffer (for framing/corruption tests).
    bool InjectRawBytes(int targetFd, const void* buf, size_t len) {
        std::lock_guard<std::mutex> lock(m_mtx);
        auto it = m_sockets.find(targetFd);
        if (it == m_sockets.end() || !it->second->open) return false;
        const auto* bytes = static_cast<const uint8_t*>(buf);
        it->second->rxBuf.insert(it->second->rxBuf.end(), bytes, bytes + len);
        m_cv.notify_all();
        return true;
    }

    ptrdiff_t Recv(int fd, void* buf, size_t len) {
        std::unique_lock<std::mutex> lock(m_mtx);
        auto it = m_sockets.find(fd);
        if (it == m_sockets.end() || !it->second->open) {
            errno = EBADF;
            return -1;
        }
        auto sock = it->second;

        auto pred = [&]() {
            return !sock->open || sock->shutDown || !sock->rxBuf.empty() || sock->peerClosed;
        };

        if (!pred()) {
            const int timeoutMs = (sock->recvTimeoutMs > 0) ? sock->recvTimeoutMs : 50;
            if (!m_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), pred)) {
                errno = EAGAIN;   // SO_RCVTIMEO expired, as a real socket reports it
                return -1;
            }
        }

        if (!sock->rxBuf.empty()) {
            size_t toRead = (std::min)(len, sock->rxBuf.size());
            if (m_maxRecvChunk > 0 && toRead > m_maxRecvChunk) {
                toRead = m_maxRecvChunk;
            }
            auto* out = static_cast<uint8_t*>(buf);
            for (size_t i = 0; i < toRead; ++i) {
                out[i] = sock->rxBuf.front();
                sock->rxBuf.pop_front();
            }
            return static_cast<ptrdiff_t>(toRead);
        }

        if (sock->peerClosed || sock->shutDown || !sock->open) {
            return 0; // EOF
        }
        errno = EAGAIN;
        return -1;
    }

    /// Generic poll helper: returns count of ready entries and populates revents[i].
    /// @param events Requested events per fd (only flagOut is looked at); may be null
    int Poll(const int* fds, short* revents, size_t count, int timeoutMs,
             short flagIn, short flagHup, short flagNval,
             const short* events = nullptr, short flagOut = 0) {
        std::unique_lock<std::mutex> lock(m_mtx);
        ++m_pollCalls;
        if (m_pollError != 0) {
            errno = m_pollError;
            return -1;
        }
        auto check = [&]() -> int {
            int ready = 0;
            for (size_t i = 0; i < count; ++i) {
                revents[i] = 0;
                auto it = m_sockets.find(fds[i]);
                if (it == m_sockets.end() || !it->second->open) {
                    revents[i] = flagNval;
                    ++ready;
                    continue;
                }
                const auto& s = it->second;
                if (s->listening && m_listenError) {
                    revents[i] = flagNval;
                    ++ready;
                } else if (s->listening) {
                    if (!s->acceptQueue.empty()) {
                        revents[i] = flagIn;
                        ++ready;
                    }
                } else {
                    if (!s->rxBuf.empty()) {
                        revents[i] = static_cast<short>(revents[i] | flagIn);
                    }
                    if (s->peerClosed || s->shutDown) {
                        revents[i] = static_cast<short>(revents[i] | flagHup);
                    }
                    if (events && flagOut && (events[i] & flagOut) && WritableLocked(*s)) {
                        revents[i] = static_cast<short>(revents[i] | flagOut);
                    }
                    if (revents[i] != 0) {
                        ++ready;
                    }
                }
            }
            return ready;
        };

        int ready = check();
        if (ready > 0 || timeoutMs == 0) {
            return ready;
        }
        const int waitMs = (timeoutMs > 0) ? timeoutMs : 10;
        m_cv.wait_for(lock, std::chrono::milliseconds(waitMs), [&]() {
            ready = check();
            return ready > 0;
        });
        return ready;
    }

    int Shutdown(int fd) {
        std::lock_guard<std::mutex> lock(m_mtx);
        auto it = m_sockets.find(fd);
        if (it == m_sockets.end()) return -1;
        it->second->shutDown = true;
        if (it->second->peerFd >= 0) {
            auto pit = m_sockets.find(it->second->peerFd);
            if (pit != m_sockets.end()) {
                pit->second->peerClosed = true;
            }
        }
        m_cv.notify_all();
        return 0;
    }

    int Close(int fd) {
        std::lock_guard<std::mutex> lock(m_mtx);
        auto it = m_sockets.find(fd);
        if (it == m_sockets.end()) return -1;
        auto sock = it->second;
        sock->open = false;
        sock->shutDown = true;
        if (sock->listening) {
            auto pit = m_portToListenFd.find(sock->boundPort);
            if (pit != m_portToListenFd.end() && pit->second == fd) {
                m_portToListenFd.erase(pit);
            }
            // Close any unaccepted queued sockets
            for (int qfd : sock->acceptQueue) {
                auto qit = m_sockets.find(qfd);
                if (qit != m_sockets.end()) {
                    qit->second->open = false;
                    if (qit->second->peerFd >= 0) {
                        auto cpit = m_sockets.find(qit->second->peerFd);
                        if (cpit != m_sockets.end()) cpit->second->peerClosed = true;
                    }
                }
            }
            sock->acceptQueue.clear();
        }
        if (sock->peerFd >= 0) {
            auto pit = m_sockets.find(sock->peerFd);
            if (pit != m_sockets.end()) {
                pit->second->peerClosed = true;
            }
        }
        m_cv.notify_all();
        return 0;
    }

private:
    bool WritableLocked(const SocketEntry& s) const {
        if (s.peerFd < 0 || s.peerClosed || s.shutDown) return false;
        auto pit = m_sockets.find(s.peerFd);
        if (pit == m_sockets.end() || !pit->second->open) return false;
        return m_sendCapacity == 0 || pit->second->rxBuf.size() < m_sendCapacity;
    }

    std::mutex m_mtx;
    std::condition_variable m_cv;
    std::map<int, std::shared_ptr<SocketEntry>> m_sockets;
    std::map<uint16_t, int> m_portToListenFd;
    int m_nextFd = 10;
    size_t m_maxSendChunk = 0;
    size_t m_maxRecvChunk = 0;
    size_t m_sendCapacity = 0;
    int m_acceptError = 0;
    int m_acceptCalls = 0;
    bool m_rcvTimeoFails = false;
    int m_pollError = 0;
    bool m_listenError = false;
    int m_pollCalls = 0;
};

} // namespace dmq_tcp_sim

#endif // DMQ_TEST_IN_MEMORY_TCP_SIM_H
