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

// winsock2.h before any windows.h, so an application that also uses sockets
// doesn't get winsock.h's conflicting definitions (winsock2.h includes windows.h)
#include <winsock2.h>
#pragma comment(lib, "ws2_32.lib")

#include "delegate-mq/delegate/DelegateOpt.h"
#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "delegate-mq/port/transport/common/DeferredLog.h"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace dmq::transport {

/// @brief Win32 named pipe transport (message mode). SUB creates the pipe
/// (server), PUB opens it (client); both ends are duplex.
/// @details Receive() waits up to the receive timeout (default 100 ms; 0 =
/// check once without waiting). Both ends run in `PIPE_NOWAIT` mode: Send()
/// fails at once, rather than blocking, when the peer isn't reading and the
/// pipe's buffer is full. A pipe that fails at once on every call (the server
/// went away) is logged once per run and waited out, so a polling loop can't spin.
class Win32PipeTransport : public ITransport
{
    XALLOCATOR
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

    /// @param pipeName e.g. `"\\\\.\\pipe\\dmq"` (ANSI, whatever UNICODE says)
    /// @return 0 on success, -1 on failure (logged).
    int Create(Type type, LPCSTR pipeName)
    {
        DeferredLog<> log("Win32PipeTransport");   // first: logs after the lock is released
        // Lock first (recursive): two Create() calls at once can't both open
        // a handle. A second Create() replaces the handle instead of leaking it.
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        Close();
        m_closing.store(false, std::memory_order_release);
        if (pipeName == nullptr) {
            log.Err("Create: no pipe name");
            return -1;
        }

        m_type = type;
        if (type == Type::PUB)
        {
            // Connect to an existing pipe (Client)
            m_hPipe = CreateFileA(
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
                    log.Err("SetNamedPipeHandleState failed (%lu)", GetLastError());
                    CloseHandle(m_hPipe);
                    m_hPipe = INVALID_HANDLE_VALUE;
                    return -1;
                }
            }
        }
        else if (type == Type::SUB)
        {
            // Create named pipe (Server)
            m_hPipe = CreateNamedPipeA(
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
            log.Err("%s %s failed (%lu)", type == Type::PUB ? "open" : "create", pipeName, GetLastError());
            return -1;
        }
        m_errLatched = false;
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
                (void)DisconnectNamedPipe(m_hPipe);   // closing anyway
            CloseHandle(m_hPipe);
            m_hPipe = INVALID_HANDLE_VALUE;
        }
    }

    /// @brief Make Receive() wait up to timeout for a message (default 100 ms).
    /// 0 = check once without waiting.
    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        const auto ms = timeout.count();
        m_recvTimeoutMs.store(ms <= 0 ? 0 : (ms > 0x7FFFFFFFLL ? 0x7FFFFFFF : static_cast<int>(ms)),
                              std::memory_order_relaxed);
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        DeferredLog<> log("Win32PipeTransport");   // first: logs after the lock is released
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (os.fail())
            return -1;

        if (m_hPipe == INVALID_HANDLE_VALUE) return -1;

        // Get payload data without string copy if possible
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            log.Err("payload too large for the buffer");
            return -1;
        }
        uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        // Prepare header values in Network Byte Order
        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);
        wireHeader.Encode(m_sendBuffer.data());

        // Copy payload after header
        if (payloadLen > 0) {
            memcpy(m_sendBuffer.data() + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        DWORD totalSize = static_cast<DWORD>(DmqHeader::HEADER_SIZE + payloadLen);
        DWORD sentLen = 0;
        // PIPE_NOWAIT: a full pipe writes nothing (sentLen 0) rather than block
        BOOL success = WriteFile(m_hPipe, m_sendBuffer.data(), totalSize, &sentLen, NULL);

        if (!success || sentLen != totalSize)
            return -1;

        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);   // nothing until a message arrives

        const int timeoutMs = m_recvTimeoutMs.load(std::memory_order_relaxed);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        DWORD failErr = 0;          // a failure to log, once, after the lock
        const char* failWhat = nullptr;
        int rc = RECEIVE_NO_DATA;

        for (;;)
        {
            if (m_closing.load(std::memory_order_acquire))
                return -1;

            bool wait = false;      // nothing yet: try again after a slice
            bool failed = false;    // fails at once every call: wait out the timeout
            {
                const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
                if (m_hPipe == INVALID_HANDLE_VALUE || m_closing.load(std::memory_order_acquire))
                    return -1;

                // Check/Accept connection (server only; ConnectNamedPipe is a server API)
                // In PIPE_NOWAIT mode ConnectNamedPipe returns FALSE with ERROR_PIPE_LISTENING
                // while waiting for a client, or ERROR_PIPE_CONNECTED if already connected.
                bool connected = true;
                bool clientGone = false;   // the client closed its end (it may have left messages)
                if (m_type == Type::SUB && !ConnectNamedPipe(m_hPipe, NULL)) {
                    const DWORD connErr = GetLastError();
                    if (connErr == ERROR_NO_DATA) {
                        // The client closed its end. What it wrote is still in
                        // the pipe: read it first, and reset the instance (so
                        // the next ConnectNamedPipe() listens) once it is empty.
                        clientGone = true;
                    } else if (connErr == ERROR_PIPE_LISTENING) {
                        connected = false;
                        wait = true;
                    } else if (connErr != ERROR_PIPE_CONNECTED) {
                        connected = false;
                        failed = true;
                        failWhat = "ConnectNamedPipe";
                        failErr = connErr;
                    }
                }

                if (connected) {
                    DWORD size = 0;
                    const BOOL success = ReadFile(m_hPipe, m_buffer.data(), static_cast<DWORD>(m_buffer.size()), &size, NULL);
                    if (success == FALSE) {
                        const DWORD err = GetLastError();
                        if (clientGone && (err == ERROR_NO_DATA || err == ERROR_BROKEN_PIPE)) {
                            // Nothing left from the closed client: reset the
                            // instance so a new client can connect
                            (void)DisconnectNamedPipe(m_hPipe);   // fails only on a bad handle; the next call reports that
                            wait = true;
                        } else if (err == ERROR_NO_DATA || err == ERROR_PIPE_LISTENING) {
                            wait = true;
                        } else if (err == ERROR_MORE_DATA) {
                            // A message larger than the buffer: read and drop
                            // the rest, so it isn't taken for the next message
                            DrainMessageLocked();
                            failWhat = "message larger than the buffer";
                            failErr = 0;
                            rc = -1;
                        } else if (err == ERROR_BROKEN_PIPE && m_type == Type::SUB) {
                            // Client disconnected: reset the server pipe instance
                            // so a new client can connect
                            (void)DisconnectNamedPipe(m_hPipe);   // fails only on a bad handle; the next call reports that
                            wait = true;
                        } else {
                            // The server went away (PUB), or another error:
                            // every call would fail at once
                            failed = true;
                            failWhat = "ReadFile";
                            failErr = err;
                        }
                    } else {
                        m_errLatched = false;
                        rc = Decode(size, is, header);
                    }
                }
                if (failed && m_errLatched)
                    failWhat = nullptr;     // reported already this run
                if (failed)
                    m_errLatched = true;
            }

            if (failWhat != nullptr) {
                if (failErr != 0)
                    DMQ_LOG_ERR("Win32PipeTransport", "%s failed (%lu)%s", failWhat, failErr,
                                failed ? ": waiting out the receive timeout until it recovers" : "");
                else
                    DMQ_LOG_WRN("Win32PipeTransport", "%s, dropped", failWhat);
                failWhat = nullptr;
            }
            if (failed) {
                WaitOut(deadline);
                return -1;
            }
            if (!wait)
                return rc;
            if (std::chrono::steady_clock::now() >= deadline)
                return RECEIVE_NO_DATA;
            Sleep(1);
        }
    }

private:
    /// A whole message (DMQ_MAX_MESSAGE_SIZE) plus header
    static constexpr size_t BUFFER_SIZE = dmq::MAX_MESSAGE_SIZE + DmqHeader::HEADER_SIZE;

    /// One message read into m_buffer: check it and point `is` at its payload
    int Decode(DWORD size, dmq::ByteReader& is, DmqHeader& header)
    {
        if (size < DmqHeader::HEADER_SIZE)
            return -1;

        // 1. Read Header directly from m_buffer (Network Byte Order)
        header.Decode(m_buffer.data());
        if (!header.IsValid())
            return -1;

        // 2. Message-mode pipe: one message per read, so the header length
        // must match exactly.
        const uint16_t payloadSize = header.GetLength();
        if (payloadSize != size - DmqHeader::HEADER_SIZE)
            return -1;

        if (payloadSize > 0)
            is.assign(m_buffer.data() + DmqHeader::HEADER_SIZE, payloadSize);
        return 0;
    }

    /// Read and drop the rest of a message ReadFile() returned ERROR_MORE_DATA for.
    void DrainMessageLocked()
    {
        for (;;) {
            DWORD got = 0;
            if (ReadFile(m_hPipe, m_buffer.data(), static_cast<DWORD>(m_buffer.size()), &got, NULL))
                return;
            if (GetLastError() != ERROR_MORE_DATA)
                return;
        }
    }

    /// Sleep until `deadline` in 1 ms steps (Close() cuts it short).
    void WaitOut(std::chrono::steady_clock::time_point deadline)
    {
        while (!m_closing.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
            Sleep(1);
    }

    std::vector<char> m_buffer = std::vector<char>(BUFFER_SIZE);       // heap: desktop only
    std::vector<char> m_sendBuffer = std::vector<char>(BUFFER_SIZE);

    Type m_type = Type::PUB;
    HANDLE m_hPipe = INVALID_HANDLE_VALUE;
    std::atomic<int> m_recvTimeoutMs{ 100 };
    std::atomic<bool> m_closing{ false };
    bool m_errLatched = false;      ///< A failing run was logged (m_mutex)
    dmq::RecursiveMutex m_mutex;
};

} // namespace dmq::transport

#endif
