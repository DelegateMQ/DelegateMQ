#ifndef CODE_SIZE_HAND_RELIABLE_RECEIVER_H
#define CODE_SIZE_HAND_RELIABLE_RECEIVER_H

// Receives frames, acknowledges each copy, and drops a retry of a frame
// already delivered.

#include "Protocol.h"
#include "UdpSocket.h"
#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <thread>
#include <utility>

class ReliableReceiver
{
public:
    using Handler = std::function<void(uint8_t msgId, Reader& payload)>;
    static constexpr size_t DUPLICATE_HISTORY = 64;   // per sender

    explicit ReliableReceiver(Handler handler) : m_handler(std::move(handler)) {}

    ~ReliableReceiver() { Stop(); }

    bool Start(uint16_t port)
    {
        if (!m_socket.Open(port))
            return false;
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

private:
    void Run()
    {
        uint8_t buffer[MAX_FRAME_SIZE];
        while (m_running) {
            Endpoint from;
            const int size = m_socket.RecvFrom(buffer, sizeof(buffer), from, 10);
            if (size < static_cast<int>(FRAME_HEADER_SIZE) || buffer[0] != FRAME_DATA)
                continue;
            // ACK every copy: the sender retries when an ACK is lost
            const uint8_t ack[FRAME_HEADER_SIZE] = { FRAME_ACK, buffer[1], buffer[2], buffer[3] };
            m_socket.SendTo(ack, sizeof(ack), from);
            const uint16_t seq = static_cast<uint16_t>((buffer[2] << 8) | buffer[3]);
            if (IsDuplicate(from, seq))
                continue;
            Reader payload(buffer + FRAME_HEADER_SIZE, static_cast<size_t>(size) - FRAME_HEADER_SIZE);
            m_handler(buffer[1], payload);
        }
    }

    bool IsDuplicate(const Endpoint& from, uint16_t seq)
    {
        std::deque<uint16_t>& seen = m_seen[from.Key()];
        if (std::find(seen.begin(), seen.end(), seq) != seen.end())
            return true;
        seen.push_back(seq);
        if (seen.size() > DUPLICATE_HISTORY)
            seen.pop_front();
        return false;
    }

    Handler m_handler;
    UdpSocket m_socket;
    std::map<uint64_t, std::deque<uint16_t>> m_seen;
    std::atomic<bool> m_running{ false };
    std::thread m_thread;
};

#endif
