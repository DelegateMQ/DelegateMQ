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
    /// A SYN answered whose handshake never completes (as NetX's
    /// SYN_RECEIVED): unaccept refuses the socket and relisten fails with
    /// NX_NOT_CLOSED until a disconnect resets it, as on NetX.
    bool synReceived = false;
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
/// Non-zero: the next that many nx_tcp_server_socket_accept() calls with no
/// client waiting answer a stray SYN: NX_IN_PROGRESS, and the handshake never
/// completes (a retransmitted or spoofed SYN).
inline std::atomic<int>& StrayHandshakes() {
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
    {
        std::lock_guard<std::mutex> lock(ip->mtx);
        ip->rx[s].clear();
    }
    return NX_SUCCESS;
}

inline UINT nx_tcp_socket_delete(NX_TCP_SOCKET* s) {
    if (!s || !s->ip) return 1;
    std::lock_guard<std::mutex> lock(s->ip->mtx);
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
    ip->listeners[port] = s;
    return NX_SUCCESS;
}

inline UINT nx_tcp_server_socket_relisten(NX_IP* ip, UINT port, NX_TCP_SOCKET* s) {
    if (const UINT fail = dmq_netx_mock::RelistenFailure().load()) {
        return fail;
    }
    std::lock_guard<std::mutex> lock(ip->mtx);
    if (s->synReceived) {
        return NX_NOT_CLOSED;   // NetX: the socket must be CLOSED
    }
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
    if (s->synReceived) {
        return NX_NOT_LISTEN_STATE;   // NetX: not disconnected yet, nothing changed
    }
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

inline UINT nx_tcp_server_socket_accept(NX_TCP_SOCKET* s, ULONG waitTicks) {
    if (!s || !s->ip) return 1;
    if (const UINT fail = dmq_netx_mock::AcceptFailure().load()) {
        return fail;
    }
    std::unique_lock<std::mutex> lock(s->ip->mtx);
    auto pred = [&]() { return !s->ip->pendingClients[s->port].empty() || !s->listening; };
    if (s->synReceived) {
        return NX_IN_PROGRESS;
    }
    if (!pred() && s->listening && dmq_netx_mock::StrayHandshakes().load() > 0) {
        dmq_netx_mock::StrayHandshakes().store(dmq_netx_mock::StrayHandshakes().load() - 1);
        s->synReceived = true;
        return NX_IN_PROGRESS;
    }
    if (!pred()) {
        if (waitTicks == NX_NO_WAIT) return NX_NOT_CONNECTED;
        s->ip->cv.wait_for(lock, std::chrono::milliseconds(waitTicks), pred);
    }
    if (!s->listening || s->ip->pendingClients[s->port].empty()) {
        return NX_NOT_CONNECTED;
    }
    NX_TCP_SOCKET* client = s->ip->pendingClients[s->port].front();
    s->ip->pendingClients[s->port].pop_front();
    s->peer = client;
    s->connected = true;
    s->peerClosed = false;
    client->peer = s;
    client->connected = true;
    client->peerClosed = false;
    s->ip->cv.notify_all();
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
    s->synReceived = false;   // NetX resets a half-open handshake
    if (s->peer) {
        s->peer->peerClosed = true;
        s->peer->peer = nullptr;
        s->peer = nullptr;
    }
    s->connected = false;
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
