#ifndef DMQ_TEST_MOCK_NETX_API_H
#define DMQ_TEST_MOCK_NETX_API_H

/// @file nx_api.h (unit-test mock)
/// @brief Lightweight in-memory ThreadX + NetX Duo TCP mock for zero-hardware
/// unit testing of NetXTcpTransport (coalesced packets, fragmented packets,
/// zero-byte append checking, packet leak tracking, SERVER relisten).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

using UINT  = unsigned int;
using ULONG = unsigned long;
using UCHAR = unsigned char;
using CHAR  = char;
#ifndef VOID
#define VOID void  // real ThreadX (tx_port.h) and winnt.h both define VOID as a macro
#endif

#define TX_NO_INHERIT              0u
#define TX_WAIT_FOREVER            0xFFFFFFFFUL
#define TX_TIMER_TICKS_PER_SECOND  1000u

#define NX_NULL                    nullptr
#define NX_NO_WAIT                 0UL
#define NX_WAIT_FOREVER            0xFFFFFFFFUL
#define NX_ANY_PORT                0u
#define NX_IP_NORMAL               0UL
#define NX_FRAGMENT_OKAY           0UL
#define NX_TCP_PACKET              1UL

#define NX_SUCCESS                 0x00u
#define NX_NO_PACKET               0x01u
#define NX_SIZE_ERROR              0x09u
#define NX_NOT_CONNECTED           0x38u
#define NX_CONNECTION_PENDING      0x48u
#define NX_IN_PROGRESS             0x37u
#define NX_NOT_CLOSED              0x35u
#define NX_NOT_LISTEN_STATE        0x36u
#define NX_TCP_CLOSED              1u
#define NX_TCP_LISTEN_STATE        2u
#define NX_TCP_SYN_RECEIVED        4u
#define NX_TCP_ESTABLISHED         5u
#define NX_NOT_ENABLED             0x14u

struct TX_MUTEX {
    std::recursive_mutex* mtx = nullptr;
};

inline UINT tx_mutex_create(TX_MUTEX* m, CHAR*, UINT) {
    m->mtx = new std::recursive_mutex();
    return 0;
}
inline UINT tx_mutex_delete(TX_MUTEX* m) {
    delete m->mtx;
    m->mtx = nullptr;
    return 0;
}
inline UINT tx_mutex_get(TX_MUTEX* m, ULONG) {
    if (m && m->mtx) m->mtx->lock();
    return 0;
}
inline UINT tx_mutex_put(TX_MUTEX* m) {
    if (m && m->mtx) m->mtx->unlock();
    return 0;
}
inline UINT tx_thread_sleep(ULONG ticks) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ticks));
    return 0;
}

struct NX_PACKET {
    std::vector<uint8_t> data;
    ULONG nx_packet_length = 0;
};

struct NX_PACKET_POOL {
    std::atomic<int> allocated{ 0 };
    std::atomic<int> zeroByteAppendAttempts{ 0 };
};

struct NX_TCP_SOCKET;

struct NX_IP {
    std::mutex mtx;
    std::condition_variable cv;
    std::map<UINT, NX_TCP_SOCKET*> listeners;
    std::map<UINT, std::deque<NX_TCP_SOCKET*>> pendingClients;
    /// Per-socket RX queues. Kept here, not in NX_TCP_SOCKET, because the
    /// transport memsets its socket (fine for the real C struct, UB on a deque).
    std::map<NX_TCP_SOCKET*, std::deque<NX_PACKET*>> rx;
    /// Optional RX chunk splitting: if > 0, incoming sends are split into
    /// packets of at most rxSplitSize bytes to test fragmented reassembly.
    size_t rxSplitSize = 0;
};

struct NX_TCP_SOCKET {
    ULONG nx_tcp_socket_id = 0;
    NX_IP* ip = nullptr;
    UINT port = 0;
    bool listening = false;
    bool connected = false;
    bool peerClosed = false;
    /// NetX's state, as far as the transport sees it: CLOSED, LISTEN_STATE,
    /// SYN_RECEIVED (an accept() waiting: NetX moves a listening socket there
    /// on the first accept(), SYN or not) and ESTABLISHED. Unaccept refuses
    /// SYN_RECEIVED and ESTABLISHED, relisten and delete need CLOSED, as on NetX.
    UINT nx_tcp_socket_state = NX_TCP_CLOSED;
    /// NetX reset a handshake on it: back in LISTEN, but no longer the port's
    /// listen socket, so accept() never completes (NetX sends its SYN-ACKs to
    /// 0.0.0.0) until unaccept and relisten.
    bool orphaned = false;
    NX_TCP_SOCKET* peer = nullptr;
};

inline UINT nx_packet_allocate(NX_PACKET_POOL* pool, NX_PACKET** pkt_ptr, ULONG, ULONG) {
    if (!pool || !pkt_ptr) return 1;
    *pkt_ptr = new NX_PACKET();
    pool->allocated.fetch_add(1);
    return NX_SUCCESS;
}

inline UINT nx_packet_release(NX_PACKET* pkt) {
    if (!pkt) return 1;
    // Track release via global active pool pointer if registered
    delete pkt;
    return NX_SUCCESS;
}

namespace dmq_netx_mock {
inline NX_PACKET_POOL*& ActivePool() {
    static NX_PACKET_POOL* p = nullptr;
    return p;
}
/// Non-zero: nx_tcp_server_socket_relisten() fails with this status (and
/// attaches nothing), to test the transport's handling of a failed relisten.
inline std::atomic<UINT>& RelistenFailure() {
    static std::atomic<UINT> status{ 0 };
    return status;
}
/// Non-zero: nx_tcp_server_socket_accept() fails at once with this status,
/// to test the transport's handling of an accept error.
inline std::atomic<UINT>& AcceptFailure() {
    static std::atomic<UINT> status{ 0 };
    return status;
}
/// Non-zero: the next that many nx_tcp_socket_info_get() calls on a server
/// socket waiting in SYN_RECEIVED first reset it to LISTEN, as NetX does when
/// a handshake's SYN-ACK retries run out.
inline std::atomic<int>& HandshakeResets() {
    static std::atomic<int> count{ 0 };
    return count;
}
/// Like HandshakeResets(), but done by the next nx_tcp_socket_receive() on
/// another socket of the port: NetX resets the spare while the connection
/// waits for data, after the transport last checked the spare.
inline std::atomic<int>& HandshakeResetsDuringReceive() {
    static std::atomic<int> count{ 0 };
    return count;
}
/// Counts nx_tcp_server_socket_relisten() calls (an idle spare must not churn).
inline std::atomic<int>& RelistenCalls() {
    static std::atomic<int> count{ 0 };
    return count;
}
/// Counts nx_tcp_socket_delete() calls NetX would refuse (socket not CLOSED):
/// the transport then memsets a socket NetX still links.
inline std::atomic<int>& DeleteRefused() {
    static std::atomic<int> count{ 0 };
    return count;
}
} // namespace dmq_netx_mock

inline UINT nx_packet_release_tracked(NX_PACKET* pkt) {
    if (!pkt) return 1;
    if (auto* p = dmq_netx_mock::ActivePool()) {
        p->allocated.fetch_sub(1);
    }
    delete pkt;
    return NX_SUCCESS;
}

#define nx_packet_release nx_packet_release_tracked

inline UINT nx_packet_data_append(NX_PACKET* pkt, VOID* data, ULONG size, NX_PACKET_POOL* pool, ULONG) {
    if (!pkt || !pool) return 1;
    if (size == 0) {
        // Real NetX Duo checked API rejects 0-byte appends with NX_SIZE_ERROR!
        pool->zeroByteAppendAttempts.fetch_add(1);
        return NX_SIZE_ERROR;
    }
    const auto* b = static_cast<const uint8_t*>(data);
    pkt->data.insert(pkt->data.end(), b, b + size);
    pkt->nx_packet_length = static_cast<ULONG>(pkt->data.size());
    return NX_SUCCESS;
}

inline UINT nx_packet_length_get(NX_PACKET* pkt, ULONG* len) {
    if (!pkt || !len) return 1;
    *len = pkt->nx_packet_length;
    return NX_SUCCESS;
}

inline UINT nx_packet_data_extract_offset(NX_PACKET* pkt, ULONG offset, VOID* dst, ULONG len, ULONG* copied) {
    if (!pkt || !dst || !copied) return 1;
    if (offset >= pkt->data.size()) {
        *copied = 0;
        return NX_SUCCESS;
    }
    const ULONG avail = static_cast<ULONG>(pkt->data.size() - offset);
    const ULONG n = (len < avail) ? len : avail;
    std::memcpy(dst, pkt->data.data() + offset, n);
    *copied = n;
    return NX_SUCCESS;
}

inline UINT nx_tcp_socket_create(NX_IP* ip, NX_TCP_SOCKET* s, CHAR*, ULONG, ULONG, UINT, ULONG,
                                 VOID (*)(NX_TCP_SOCKET*), VOID (*)(NX_TCP_SOCKET*)) {
    if (!ip || !s) return 1;
    s->nx_tcp_socket_id = 0x54435020UL;
    s->ip = ip;
    s->connected = false;
    s->listening = false;
    s->peerClosed = false;
    s->peer = nullptr;
    s->orphaned = false;
    s->nx_tcp_socket_state = NX_TCP_CLOSED;
    {
        std::lock_guard<std::mutex> lock(ip->mtx);
        ip->rx[s].clear();
    }
    return NX_SUCCESS;
}

inline UINT nx_tcp_socket_delete(NX_TCP_SOCKET* s) {
    if (!s || !s->ip) return 1;
    std::lock_guard<std::mutex> lock(s->ip->mtx);
    if (s->nx_tcp_socket_state != NX_TCP_CLOSED) {
        dmq_netx_mock::DeleteRefused().fetch_add(1);
        return NX_NOT_CLOSED;
    }
    while (!s->ip->rx[s].empty()) {
        nx_packet_release_tracked(s->ip->rx[s].front());
        s->ip->rx[s].pop_front();
    }
    s->ip->rx.erase(s);
    s->nx_tcp_socket_id = 0;
    s->connected = false;
    s->listening = false;
    s->peer = nullptr;
    return NX_SUCCESS;
}

inline UINT nx_tcp_server_socket_listen(NX_IP* ip, UINT port, NX_TCP_SOCKET* s, UINT,
                                        VOID (*)(NX_TCP_SOCKET*, UINT)) {
    std::lock_guard<std::mutex> lock(ip->mtx);
    s->port = port;
    s->listening = true;
    s->orphaned = false;
    s->nx_tcp_socket_state = NX_TCP_LISTEN_STATE;
    ip->listeners[port] = s;
    return NX_SUCCESS;
}

inline UINT nx_tcp_server_socket_relisten(NX_IP* ip, UINT port, NX_TCP_SOCKET* s) {
    if (const UINT fail = dmq_netx_mock::RelistenFailure().load()) {
        return fail;
    }
    std::lock_guard<std::mutex> lock(ip->mtx);
    dmq_netx_mock::RelistenCalls().fetch_add(1);
    if (s->nx_tcp_socket_state != NX_TCP_CLOSED) {
        return NX_NOT_CLOSED;   // NetX: the socket must be CLOSED
    }
    s->nx_tcp_socket_state = NX_TCP_LISTEN_STATE;
    s->orphaned = false;
    s->port = port;
    s->listening = true;
    s->connected = false;
    s->peerClosed = false;
    s->peer = nullptr;
    ip->listeners[port] = s;
    if (!ip->pendingClients[port].empty()) {
        ip->cv.notify_all();
        return NX_CONNECTION_PENDING;
    }
    return NX_SUCCESS;
}

inline UINT nx_tcp_server_socket_unaccept(NX_TCP_SOCKET* s) {
    if (!s || !s->ip) return NX_SUCCESS;
    std::lock_guard<std::mutex> lock(s->ip->mtx);
    if (s->nx_tcp_socket_state == NX_TCP_SYN_RECEIVED || s->nx_tcp_socket_state == NX_TCP_ESTABLISHED) {
        return NX_NOT_LISTEN_STATE;   // NetX: not disconnected yet, nothing changed
    }
    s->nx_tcp_socket_state = NX_TCP_CLOSED;
    s->orphaned = false;
    if (s->peer) {
        s->peer->peerClosed = true;
        s->peer->peer = nullptr;
        s->peer = nullptr;
    }
    s->connected = false;
    s->peerClosed = false;
    while (!s->ip->rx[s].empty()) {
        nx_packet_release_tracked(s->ip->rx[s].front());
        s->ip->rx[s].pop_front();
    }
    s->ip->cv.notify_all();
    return NX_SUCCESS;
}

inline UINT nx_tcp_server_socket_unlisten(NX_IP* ip, UINT port) {
    if (!ip) return NX_SUCCESS;
    std::lock_guard<std::mutex> lock(ip->mtx);
    ip->listeners.erase(port);
    ip->pendingClients.erase(port);
    ip->cv.notify_all();
    return NX_SUCCESS;
}

namespace dmq_netx_mock {
/// NetX gives up a half-open handshake: the socket goes back to LISTEN,
/// orphaned. Under ip->mtx.
inline void ResetHandshake(NX_TCP_SOCKET* s) {
    s->nx_tcp_socket_state = NX_TCP_LISTEN_STATE;
    s->orphaned = true;
}
/// Connect a listening server socket and a client (NetX's handshake). Under ip->mtx.
inline void Pair(NX_TCP_SOCKET* server, NX_TCP_SOCKET* client) {
    server->peer = client;
    server->connected = true;
    server->peerClosed = false;
    server->nx_tcp_socket_state = NX_TCP_ESTABLISHED;
    client->peer = server;
    client->connected = true;
    client->peerClosed = false;
    client->nx_tcp_socket_state = NX_TCP_ESTABLISHED;
    server->ip->cv.notify_all();
}
} // namespace dmq_netx_mock

/// As NetX: the first accept() on a listening socket moves it to SYN_RECEIVED
/// whether or not a client is waiting; NX_NO_WAIT then returns NX_IN_PROGRESS,
/// and a client that connects later completes it in the background
/// (nx_tcp_client_socket_connect()). A wait that times out returns it to LISTEN.
inline UINT nx_tcp_server_socket_accept(NX_TCP_SOCKET* s, ULONG waitTicks) {
    if (!s || !s->ip) return 1;
    if (const UINT fail = dmq_netx_mock::AcceptFailure().load()) {
        return fail;
    }
    std::unique_lock<std::mutex> lock(s->ip->mtx);
    if (s->nx_tcp_socket_state == NX_TCP_ESTABLISHED) {
        return NX_SUCCESS;
    }
    if (s->nx_tcp_socket_state != NX_TCP_LISTEN_STATE && s->nx_tcp_socket_state != NX_TCP_SYN_RECEIVED) {
        return NX_NOT_LISTEN_STATE;
    }
    s->nx_tcp_socket_state = NX_TCP_SYN_RECEIVED;
    auto& pending = s->ip->pendingClients[s->port];
    if (s->orphaned) {
        // Never completes: NetX answers no client on it
        if (waitTicks != NX_NO_WAIT) {
            s->ip->cv.wait_for(lock, std::chrono::milliseconds(waitTicks), [&]() { return !s->listening; });
        }
        return NX_IN_PROGRESS;
    }
    auto pred = [&]() { return s->connected || !pending.empty() || !s->listening; };
    if (!pred()) {
        if (waitTicks == NX_NO_WAIT) return NX_IN_PROGRESS;
        s->ip->cv.wait_for(lock, std::chrono::milliseconds(waitTicks), pred);
    }
    if (s->connected) {
        return NX_SUCCESS;
    }
    if (!s->listening || pending.empty()) {
        s->nx_tcp_socket_state = NX_TCP_LISTEN_STATE;
        return NX_NOT_CONNECTED;
    }
    NX_TCP_SOCKET* client = pending.front();
    pending.pop_front();
    dmq_netx_mock::Pair(s, client);
    return NX_SUCCESS;
}

inline UINT nx_tcp_socket_info_get(NX_TCP_SOCKET* s, ULONG*, ULONG*, ULONG*, ULONG*, ULONG*, ULONG*, ULONG*,
                                   ULONG* state, ULONG*, ULONG*, ULONG*) {
    if (!s || !s->ip) return 1;
    std::lock_guard<std::mutex> lock(s->ip->mtx);
    if (s->nx_tcp_socket_state == NX_TCP_SYN_RECEIVED && !s->connected &&
        dmq_netx_mock::HandshakeResets().load() > 0) {
        dmq_netx_mock::HandshakeResets().store(dmq_netx_mock::HandshakeResets().load() - 1);
        dmq_netx_mock::ResetHandshake(s);
    }
    if (state) *state = s->nx_tcp_socket_state;
    return NX_SUCCESS;
}

inline UINT nx_tcp_socket_state_wait(NX_TCP_SOCKET* s, UINT state, ULONG) {
    if (!s || !s->ip) return 1;
    std::lock_guard<std::mutex> lock(s->ip->mtx);
    return (state == NX_TCP_ESTABLISHED && s->connected) ? NX_SUCCESS : NX_NOT_CONNECTED;
}

inline ULONG tx_time_get() {
    return static_cast<ULONG>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline UINT nx_tcp_client_socket_bind(NX_TCP_SOCKET* s, UINT port, ULONG) {
    if (!s) return 1;
    s->port = port;
    return NX_SUCCESS;
}

inline UINT nx_tcp_client_socket_unbind(NX_TCP_SOCKET* s) {
    if (!s) return 1;
    s->port = 0;
    return NX_SUCCESS;
}

inline UINT nx_tcp_client_socket_connect(NX_TCP_SOCKET* client, ULONG, UINT serverPort, ULONG waitTicks) {
    if (!client || !client->ip) return 1;
    std::unique_lock<std::mutex> lock(client->ip->mtx);
    auto it = client->ip->listeners.find(serverPort);
    if (it == client->ip->listeners.end()) return NX_NOT_CONNECTED;

    // A listener whose accept() is waiting answers at once (NetX's IP thread)
    NX_TCP_SOCKET* listener = it->second;
    if (listener->listening && !listener->orphaned && listener->nx_tcp_socket_state == NX_TCP_SYN_RECEIVED &&
        !listener->connected && listener->peer == nullptr) {
        dmq_netx_mock::Pair(listener, client);
        return NX_SUCCESS;
    }
    client->ip->pendingClients[serverPort].push_back(client);
    client->ip->cv.notify_all();

    const ULONG ms = (waitTicks == NX_WAIT_FOREVER) ? 2000UL : waitTicks;
    if (!client->ip->cv.wait_for(lock, std::chrono::milliseconds(ms), [&]() { return client->connected; })) {
        return NX_NOT_CONNECTED;
    }
    return NX_SUCCESS;
}

inline UINT nx_tcp_socket_disconnect(NX_TCP_SOCKET* s, ULONG) {
    if (!s || !s->ip) return NX_SUCCESS;
    std::lock_guard<std::mutex> lock(s->ip->mtx);
    if (s->nx_tcp_socket_state == NX_TCP_SYN_RECEIVED && !s->connected) {
        s->nx_tcp_socket_state = NX_TCP_LISTEN_STATE;   // NetX resets a half-open handshake
        return NX_SUCCESS;
    }
    if (s->nx_tcp_socket_state != NX_TCP_ESTABLISHED) {
        return NX_NOT_CONNECTED;
    }
    if (s->peer) {
        s->peer->peerClosed = true;
        s->peer->peer = nullptr;
        s->peer = nullptr;
    }
    s->connected = false;
    // NetX: a server socket goes back to LISTEN (still bound to the port,
    // so it needs unaccept before relisten or delete); a client to CLOSED
    s->nx_tcp_socket_state = s->listening ? NX_TCP_LISTEN_STATE : NX_TCP_CLOSED;
    s->ip->cv.notify_all();
    return NX_SUCCESS;
}

inline UINT nx_tcp_socket_send(NX_TCP_SOCKET* s, NX_PACKET* pkt, ULONG) {
    if (!s || !s->ip || !pkt) return 1;
    std::lock_guard<std::mutex> lock(s->ip->mtx);
    if (!s->connected || !s->peer || s->peerClosed) {
        return NX_NOT_CONNECTED;
    }

    const size_t split = s->ip->rxSplitSize;
    if (split > 0 && pkt->data.size() > split) {
        // Split into multiple small NX_PACKETs to test fragmented stream reassembly
        size_t off = 0;
        while (off < pkt->data.size()) {
            const size_t n = (std::min)(split, pkt->data.size() - off);
            NX_PACKET* sub = new NX_PACKET();
            if (auto* p = dmq_netx_mock::ActivePool()) p->allocated.fetch_add(1);
            sub->data.assign(pkt->data.begin() + static_cast<ptrdiff_t>(off),
                             pkt->data.begin() + static_cast<ptrdiff_t>(off + n));
            sub->nx_packet_length = static_cast<ULONG>(n);
            s->ip->rx[s->peer].push_back(sub);
            off += n;
        }
        nx_packet_release_tracked(pkt);
    } else {
        s->ip->rx[s->peer].push_back(pkt);
    }
    s->ip->cv.notify_all();
    return NX_SUCCESS;
}

inline UINT nx_tcp_socket_receive(NX_TCP_SOCKET* s, NX_PACKET** pkt_ptr, ULONG waitTicks) {
    if (!s || !s->ip || !pkt_ptr) return 1;
    *pkt_ptr = nullptr;
    std::unique_lock<std::mutex> lock(s->ip->mtx);
    if (dmq_netx_mock::HandshakeResetsDuringReceive().load() > 0) {
        auto it = s->ip->listeners.find(s->port);
        NX_TCP_SOCKET* spare = (it != s->ip->listeners.end()) ? it->second : nullptr;
        if (spare && spare != s && spare->nx_tcp_socket_state == NX_TCP_SYN_RECEIVED && !spare->connected) {
            dmq_netx_mock::HandshakeResetsDuringReceive().fetch_sub(1);
            dmq_netx_mock::ResetHandshake(spare);
        }
    }
    auto pred = [&]() { return !s->ip->rx[s].empty() || s->peerClosed || !s->connected; };
    if (!pred()) {
        if (waitTicks == NX_NO_WAIT) return NX_NO_PACKET;
        if (!s->ip->cv.wait_for(lock, std::chrono::milliseconds(waitTicks), pred)) {
            return NX_NO_PACKET;
        }
    }
    if (!s->ip->rx[s].empty()) {
        *pkt_ptr = s->ip->rx[s].front();
        s->ip->rx[s].pop_front();
        return NX_SUCCESS;
    }
    return NX_NOT_CONNECTED;
}

#endif // DMQ_TEST_MOCK_NETX_API_H
