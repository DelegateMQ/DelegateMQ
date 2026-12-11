#ifndef WIN32_PIPE_TRANSPORT_H
#define WIN32_PIPE_TRANSPORT_H

/// @file Win32PipeTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
/// 
/// @brief Transport callable argument data to/from a remote using Win32 data pipe. 

#if !defined(_WIN32) && !defined(_WIN64)
    #error This code must be compiled as a Win32 or Win64 application.
#endif

// Include Winsock for htons/ntohs consistency
#include <winsock2.h>
#pragma comment(lib, "ws2_32.lib")

#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace dmq::transport {

/// @brief Win32 data pipe transport example. 
class Win32PipeTransport : public ITransport
{
public:
    enum class Type 
    {
        PUB,
        SUB
    };

    Win32PipeTransport() = default;
    
    ~Win32PipeTransport()
    {
        Close();
    }

    Win32PipeTransport(const Win32PipeTransport&) = delete;
    Win32PipeTransport& operator=(const Win32PipeTransport&) = delete;

    int Create(Type type, LPCSTR pipeName)
    {
        Close();    // a second Create() replaces the handle instead of leaking it

        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        m_closing.store(false, std::memory_order_release);
        if (pipeName == nullptr) return -1;

        m_type = type;
        if (type == Type::PUB)
        {
            // Connect to an existing pipe (Client)
            m_hPipe = CreateFile(
                pipeName,       // pipe name 
                GENERIC_READ |  // read and write access 
                GENERIC_WRITE,
                0,              // no sharing 
                NULL,           // default security attributes
                OPEN_EXISTING,  // opens existing pipe
                0,              // default attributes
                NULL);          // no template file

            // A client handle opens in byte-read, blocking mode. Match the server's
            // message-read, non-blocking mode so a duplex client can Receive(): one
            // ReadFile returns exactly one message, and an idle read doesn't block
            // (while holding m_mutex) a concurrent Send().
            if (m_hPipe != INVALID_HANDLE_VALUE)
            {
                DWORD mode = PIPE_READMODE_MESSAGE | PIPE_NOWAIT;
                if (!SetNamedPipeHandleState(m_hPipe, &mode, NULL, NULL))
                {
                    CloseHandle(m_hPipe);
                    m_hPipe = INVALID_HANDLE_VALUE;
                }
            }
        }
        else if (type == Type::SUB)
        {
            // Create named pipe (Server)
            m_hPipe = CreateNamedPipe(
                pipeName,             // pipe name 
                PIPE_ACCESS_DUPLEX,       // read/write access 
                PIPE_TYPE_MESSAGE |       // message type pipe 
                PIPE_READMODE_MESSAGE |   // message-read mode 
                PIPE_NOWAIT,              // non-blocking mode 
                PIPE_UNLIMITED_INSTANCES, // max. instances  
                static_cast<DWORD>(BUFFER_SIZE), // output buffer size 
                static_cast<DWORD>(BUFFER_SIZE), // input buffer size 
                0,                        // client time-out 
                NULL);                    // default security attribute 
        }

        if (m_hPipe == INVALID_HANDLE_VALUE)
        {
            return -1;
        }
        return 0;
    }

    void Close()
    {
        m_closing.store(true, std::memory_order_release);
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_hPipe != INVALID_HANDLE_VALUE)
        {
            // DisconnectNamedPipe is a server (SUB) only API; skip for client (PUB)
            if (m_type == Type::SUB)
                DisconnectNamedPipe(m_hPipe);
            CloseHandle(m_hPipe);
            m_hPipe = INVALID_HANDLE_VALUE;
        }
    }

    /// @brief Make Receive() wait up to timeout for a message. 0 (default) = non-blocking.
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        m_recvTimeout = (timeout.count() < 0) ? std::chrono::milliseconds(0) : timeout;
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (os.fail())
            return -1;

        if (m_hPipe == INVALID_HANDLE_VALUE) return -1;

        // Get payload data without string copy if possible
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            DMQ_LOG_ERR("Win32PipeTransport", "payload too large for static buffer");
            return -1;
        }
        uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        // Prepare header values in Network Byte Order
        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);
        wireHeader.Encode(m_sendBuffer);

        // Copy payload after header
        if (payloadLen > 0) {
            memcpy(m_sendBuffer + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        DWORD totalSize = static_cast<DWORD>(DmqHeader::HEADER_SIZE + payloadLen);
        DWORD sentLen = 0;
        BOOL success = WriteFile(m_hPipe, m_sendBuffer, totalSize, &sentLen, NULL);

        if (!success || sentLen != totalSize)
            return -1;

        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);   // nothing until a message arrives

        std::chrono::milliseconds timeout{ 0 };
        {
            const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
            timeout = m_recvTimeout;
        }

        const auto deadline = (timeout.count() > 0)
            ? (std::chrono::steady_clock::now() + timeout)
            : std::chrono::steady_clock::time_point{};

        for (;;)
        {
            if (m_closing.load(std::memory_order_acquire))
                return -1;

            {
                const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_hPipe == INVALID_HANDLE_VALUE || m_closing.load(std::memory_order_acquire))
                    return -1;

                // Check/Accept connection (server only; ConnectNamedPipe is a server API)
                // In PIPE_NOWAIT mode ConnectNamedPipe returns FALSE with ERROR_PIPE_LISTENING
                // while waiting for a client, or ERROR_PIPE_CONNECTED if already connected.
                if (m_type == Type::SUB)
                {
                    if (!ConnectNamedPipe(m_hPipe, NULL)) {
                        const DWORD connErr = GetLastError();
                        if (connErr == ERROR_NO_DATA) {
                            // The previous client closed its end: reset this pipe
                            // instance so the next ConnectNamedPipe() listens again.
                            // (Treated as "still waiting", it never reset, and a
                            // reconnecting client could never get in.)
                            DisconnectNamedPipe(m_hPipe);
                        }
                        if (connErr == ERROR_PIPE_LISTENING || connErr == ERROR_NO_DATA) {
                            if (timeout.count() == 0 || std::chrono::steady_clock::now() >= deadline)
                                return RECEIVE_NO_DATA;
                            // Wait briefly outside lock before retrying
                            goto wait_slice;
                        }
                        if (connErr != ERROR_PIPE_CONNECTED) {
                            return -1;
                        }
                    }
                }

                DWORD size = 0;
                BOOL success = ReadFile(m_hPipe, m_buffer, static_cast<DWORD>(BUFFER_SIZE), &size, NULL);

                if (success == FALSE) {
                    const DWORD err = GetLastError();
                    if (err == ERROR_NO_DATA || err == ERROR_PIPE_LISTENING) {
                        if (timeout.count() == 0 || std::chrono::steady_clock::now() >= deadline)
                            return RECEIVE_NO_DATA;
                        goto wait_slice;
                    }
                    // Client disconnected: reset the server pipe instance so a new client can connect
                    if (err == ERROR_BROKEN_PIPE && m_type == Type::SUB) {
                        DisconnectNamedPipe(m_hPipe);
                    }
                    return -1;  // includes ERROR_MORE_DATA: message larger than the buffer
                }

                if (size < DmqHeader::HEADER_SIZE)
                    return -1;

                // 1. Read Header directly from m_buffer (Network Byte Order)
                header.Decode(m_buffer);

                if (!header.IsValid()) {
                    return -1;
                }

                // 2. Write payload to provided stream. Message-mode pipe: one message
                // per read, so the header length must match exactly.
                uint16_t payloadSize = header.GetLength();
                if (payloadSize != size - DmqHeader::HEADER_SIZE)
                    return -1;

                if (payloadSize > 0) {
                    is.assign(m_buffer + DmqHeader::HEADER_SIZE, payloadSize);
                }

                return 0;
            }

        wait_slice:
            Sleep(1);
        }
    }

private:
    // Increase buffer to Max Packet Size (64KB) to avoid truncation
    static constexpr size_t BUFFER_SIZE = 65536;
    char m_buffer[BUFFER_SIZE] = { 0 };
    char m_sendBuffer[BUFFER_SIZE] = { 0 };

    Type m_type = Type::PUB;
    HANDLE m_hPipe = INVALID_HANDLE_VALUE;
    std::chrono::milliseconds m_recvTimeout{ 0 };
    std::atomic<bool> m_closing{ false };
    dmq::RecursiveMutex m_mutex;
};

} // namespace dmq::transport

#endif
