#ifndef CODE_SIZE_HAND_RELIABLE_SENDER_H
#define CODE_SIZE_HAND_RELIABLE_SENDER_H

// Sends each frame until it is acknowledged: a retry every ACK_TIMEOUT, up
// to MAX_RETRIES, then reported as failed.

#include "Protocol.h"
#include "UdpSocket.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

class ReliableSender
{
public:
    using Clock = std::chrono::steady_clock;
    using AckedFn = std::function<void()>;
    using FailedFn = std::function<void(uint8_t msgId, uint16_t seq)>;
    static constexpr std::chrono::milliseconds ACK_TIMEOUT{ 1000 };
    static constexpr int MAX_RETRIES = 3;

    ReliableSender(AckedFn onAcked, FailedFn onFailed)
        : m_onAcked(std::move(onAcked)), m_onFailed(std::move(onFailed)) {}

    ~ReliableSender() { Stop(); }

    bool Start(const char* addr, uint16_t port)
    {
        if (!m_socket.Open(0))
            return false;
        m_peer = MakeEndpoint(addr, port);
        m_running = true;
        m_thread = std::thread([this] { Run(); });
        return true;
    }

    void Stop()
    {
        m_running = false;
        if (m_thread.joinable())
            m_thread.join();
    }

    template <typename Msg>
    void Send(const Msg& msg)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const uint16_t seq = ++m_seq;
        Writer w;
        w.U8(FRAME_DATA);
        w.U8(IdOf(msg));
        w.U16(seq);
        Encode(w, msg);
        m_pending[seq] = Pending{ w.bytes, Clock::now(), 0 };
        m_socket.SendTo(w.bytes.data(), w.bytes.size(), m_peer);
    }

private:
    struct Pending
    {
        std::vector<uint8_t> frame;
        Clock::time_point sent;
        int retries;
    };

    // Receives ACKs and retries what timed out
    void Run()
    {
        uint8_t buffer[MAX_FRAME_SIZE];
        while (m_running) {
            Endpoint from;
            const int size = m_socket.RecvFrom(buffer, sizeof(buffer), from, 10);
            if (size >= static_cast<int>(FRAME_HEADER_SIZE) && buffer[0] == FRAME_ACK)
                OnAck(static_cast<uint16_t>((buffer[2] << 8) | buffer[3]));
            CheckTimeouts();
        }
    }

    void OnAck(uint16_t seq)
    {
        bool acked;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            acked = m_pending.erase(seq) > 0;
        }
        if (acked)
            m_onAcked();
    }

    void CheckTimeouts()
    {
        std::vector<std::pair<uint8_t, uint16_t>> failed;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto now = Clock::now();
            for (auto it = m_pending.begin(); it != m_pending.end();) {
                Pending& p = it->second;
                if (now - p.sent < ACK_TIMEOUT) {
                    ++it;
                } else if (p.retries == MAX_RETRIES) {
                    failed.emplace_back(p.frame[1], it->first);
                    it = m_pending.erase(it);
                } else {
                    p.retries++;
                    p.sent = now;
                    m_socket.SendTo(p.frame.data(), p.frame.size(), m_peer);
                    ++it;
                }
            }
        }
        for (const auto& f : failed)   // outside the lock: the callback may send
            m_onFailed(f.first, f.second);
    }

    AckedFn m_onAcked;
    FailedFn m_onFailed;
    UdpSocket m_socket;
    Endpoint m_peer;
    std::mutex m_mutex;
    std::map<uint16_t, Pending> m_pending;
    uint16_t m_seq = 0;
    std::atomic<bool> m_running{ false };
    std::thread m_thread;
};

#endif
