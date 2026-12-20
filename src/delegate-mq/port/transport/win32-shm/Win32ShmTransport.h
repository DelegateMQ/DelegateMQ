#ifndef DMQ_WIN32_SHM_TRANSPORT_H
#define DMQ_WIN32_SHM_TRANSPORT_H

/// @file Win32ShmTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Shared-memory transport between two processes on one Windows machine:
/// a ShmRingTransport over a named file mapping, woken by named events.
///
/// @details
/// - **Region:** a page-file-backed mapping `Local\dmq-shm-<name>` holding the
///   ShmControlBlock. Side A creates it (or opens one left by a peer) and
///   initializes it; side B opens it and fails until side A has. Windows removes
///   the mapping when the last handle closes, so nothing is left behind.
/// - **Wake-up:** two auto-reset events, `Local\dmq-shm-<name>-a` (data for side
///   A) and `-b` (data for side B). Send() sets the peer's event; a Receive() that
///   finds its ring empty waits on its own for up to the receive timeout. An
///   auto-reset event stays set until a wait consumes it, so no wake-up is lost.
/// - Both processes must build with the same DMQ_SHM_SLOT_COUNT / DMQ_SHM_MAX_PAYLOAD
///   (or template arguments); side B's Create() fails on a mismatch.
/// - Start side A first, and don't restart it while side B runs: side A's
///   Create() empties the rings. Side B may close and reopen freely.
/// - **Liveness:** side A records its process ID in the region. A second side A
///   fails while the first is alive, instead of resetting its rings, whatever
///   layout either was built with; side B attaches only while side A's process
///   is alive.
/// - `Local\` names are per login session; another session can't open them.
///
/// @code
///   dmq::transport::Win32ShmTransport<> a;   // process 1
///   a.Create("demo", dmq::transport::Win32ShmTransport<>::Side::A);
///   dmq::transport::Win32ShmTransport<> b;   // process 2, after process 1
///   while (b.Create("demo", dmq::transport::Win32ShmTransport<>::Side::B) != 0) Sleep(100);
/// @endcode
///
/// @note Desktop-only (Windows API), not included by DelegateMQ.h: include this header.

#if !defined(_WIN32)
#error "Win32ShmTransport.h is for Windows; on Linux use LinuxShmTransport.h"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "delegate-mq/port/transport/shm-ring/ShmRingTransport.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <new>
#include <thread>

namespace dmq::transport {

template <size_t SlotCount = dmq::SHM_SLOT_COUNT, size_t MaxPayload = dmq::SHM_MAX_PAYLOAD>
class Win32ShmTransport : public ShmRingTransport<SlotCount, MaxPayload>, private IShmSignal
{
    using Base = ShmRingTransport<SlotCount, MaxPayload>;
    static_assert(sizeof(typename Base::ControlBlock) <= 0xFFFFFFFFu, "Win32ShmTransport: region too large for one mapping size argument");

public:
    using typename Base::ControlBlock;
    using typename Base::Side;

    Win32ShmTransport() = default;
    ~Win32ShmTransport() override { Close(); }

    /// @brief Open this side of the link named `name`.
    /// @param[in] name Link name shared by both processes (letters, digits, '-', '_').
    /// @param[in] side Side::A creates and initializes the region; Side::B opens it.
    /// @return 0 on success; -1 on failure (side B: side A not up yet, or built
    /// with another layout, so retry; side A: another live side A holds the link).
    int Create(const char* name, Side side)
    {
        Close();
        const std::lock_guard<std::mutex> lock(m_osMutex);
        m_side = side;
        if (!name || !*name)
            return -1;

        char mapName[MAX_NAME], evA[MAX_NAME], evB[MAX_NAME];
        if (!MakeName(mapName, name, "") || !MakeName(evA, name, "-a") || !MakeName(evB, name, "-b"))
            return -1;

        const DWORD size = static_cast<DWORD>(sizeof(ControlBlock));
        bool existed = false;
        if (side == Side::A) {
            // Creates the mapping, or opens one that is still held (a running
            // side B, or another side A: checked below)
            m_mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, size, mapName);
            existed = m_mapping && GetLastError() == ERROR_ALREADY_EXISTS;
        }
        else {
            m_mapping = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, mapName);
        }
        if (!m_mapping)
            return FailLocked();

        void* view = MapViewOfFile(m_mapping, FILE_MAP_ALL_ACCESS, 0, 0, size);
        if (!view)
            return FailLocked();
        m_view = view;

        // Side B: the region must be large enough before it is read
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(view, &info, sizeof(info)) == 0 || info.RegionSize < size)
            return FailLocked();

        // The header's offsets don't depend on the layout: a side A of any
        // build that is still alive owns the region
        const ControlBlock* existing = static_cast<const ControlBlock*>(view);
        const bool liveA = existing->magic.load(std::memory_order_acquire) == ControlBlock::MAGIC &&
                           IsAlive(existing->ownerA.load(std::memory_order_acquire));
        if (side == Side::A ? (existed && liveA) : !liveA)
            return FailLocked();

        // Side A constructs the block in the fresh mapping (Create() then Init()s it);
        // side B uses the one side A built
        ControlBlock* block = (side == Side::A) ? new (view) ControlBlock() : static_cast<ControlBlock*>(view);

        // Auto-reset, initially clear; whichever side comes first creates each
        m_ownEvent = CreateEventA(nullptr, FALSE, FALSE, side == Side::A ? evA : evB);
        m_peerEvent = CreateEventA(nullptr, FALSE, FALSE, side == Side::A ? evB : evA);
        if (!m_ownEvent || !m_peerEvent)
            return FailLocked();
        if (side == Side::A) {
            // Events reused from a peer still running may be left set
            ResetEvent(m_ownEvent);
            ResetEvent(m_peerEvent);
        }

        // Side A records its process ID before marking the block initialized
        m_waitErrLatched = false;
        if (Base::CreateOwned(*block, side, this, side == Side::A ? static_cast<uint32_t>(GetCurrentProcessId()) : 0u) != 0)
            return FailLocked();
        return 0;
    }

    /// @brief ShmRingTransport::Receive(), then report a failed wait for data
    /// (TRANSPORT_ERR_RECV_FAILED, aux = the OS error), once per run of
    /// failures, after the receive lock is released.
    int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        const int rc = Base::Receive(is, header);
        const uint32_t err = m_waitErr.exchange(0u, std::memory_order_acq_rel);
        if (err != 0u) {
            DMQ_LOG_ERR(NAME, "waiting for data failed (error %u): each wait sleeps out its timeout", static_cast<unsigned>(err));
            dmq::ReportError(dmq::ErrorSource::TRANSPORT, dmq::transport::TRANSPORT_ERR_RECV_FAILED,
                             static_cast<int>(err), 0, 0, NAME);
        }
        return rc;
    }

    /// @brief Close this side and release its handles. Safe to call more than
    /// once, from any thread.
    /// @note Waits for a Receive() in progress on another thread (up to the
    /// receive timeout).
    void Close()
    {
        const std::lock_guard<std::mutex> lock(m_osMutex);
        CloseLocked();
    }

private:
    void CloseLocked()
    {
        const bool wasOpen = Base::IsOpen();
        Base::Close();
        if (wasOpen && m_view && m_side == Side::A)
            static_cast<ControlBlock*>(m_view)->ownerA.store(0, std::memory_order_release);
        if (m_view) { UnmapViewOfFile(m_view); m_view = nullptr; }
        if (m_mapping) { CloseHandle(m_mapping); m_mapping = nullptr; }
        if (m_ownEvent) { CloseHandle(m_ownEvent); m_ownEvent = nullptr; }
        if (m_peerEvent) { CloseHandle(m_peerEvent); m_peerEvent = nullptr; }
    }

    static constexpr size_t MAX_NAME = 128;

    static bool MakeName(char* out, const char* name, const char* suffix)
    {
        const int n = snprintf(out, MAX_NAME, "Local\\dmq-shm-%s%s", name, suffix);
        return n > 0 && n < static_cast<int>(MAX_NAME);
    }

    /// True if process `pid` is running (access denied: it exists, another user's)
    /// True if process `pid` is running. Waits on the process handle (zero
    /// timeout): an exit code alone can't tell, since a process may exit with
    /// STILL_ACTIVE (259).
    /// @note Only the process ID is checked: once a crashed side A's ID is
    /// reused by another process, the region reads as held. Close side B (the
    /// last handle out removes the region) to recover.
    static bool IsAlive(uint32_t pid)
    {
        if (pid == 0u)
            return false;
        const HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
        if (h) {
            const DWORD rc = WaitForSingleObject(h, 0);
            CloseHandle(h);
            return rc == WAIT_TIMEOUT;
        }
        if (GetLastError() != ERROR_ACCESS_DENIED)
            return false;   // no such process
        // Another user's (or an elevated) process: query its exit code instead
        const HANDLE q = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
        if (!q)
            return true;    // it exists; assume it runs
        DWORD code = 0;
        const BOOL ok = GetExitCodeProcess(q, &code);
        CloseHandle(q);
        return ok && code == STILL_ACTIVE;
    }

    int FailLocked()
    {
        CloseLocked();
        return -1;
    }

    // IShmSignal
    void NotifyPeer() override { SetEvent(m_peerEvent); }

    bool WaitForData(std::chrono::milliseconds timeout) override
    {
        const auto ms = timeout.count();
        const DWORD wait = ms <= 0 ? 0 : (ms >= static_cast<long long>(INFINITE) ? INFINITE - 1 : static_cast<DWORD>(ms));
        const DWORD rc = WaitForSingleObject(m_ownEvent, wait);
        if (rc == WAIT_FAILED) {
            WaitFailed(static_cast<uint32_t>(GetLastError()), std::chrono::milliseconds(wait));
            return false;
        }
        m_waitErrLatched = false;
        return rc == WAIT_OBJECT_0;
    }

    /// The wait itself failed (a broken handle): sleep out the timeout so the
    /// caller doesn't spin, and leave the error for Receive() to report, once
    /// per run. Called under the receive lock.
    void WaitFailed(uint32_t err, std::chrono::milliseconds timeout)
    {
        if (!m_waitErrLatched) {
            m_waitErrLatched = true;
            m_waitErr.store(err == 0u ? 1u : err, std::memory_order_release);
        }
        if (timeout.count() > 0)
            std::this_thread::sleep_for(timeout);
    }

    static constexpr const char* NAME = "Win32ShmTransport";

    std::atomic<uint32_t> m_waitErr{ 0u };   // a failed wait's error, for Receive() to report
    bool m_waitErrLatched = false;           // reported this run of failures (receive lock)
    Side m_side = Side::A;
    std::mutex m_osMutex;               // Create()/Close(): the handles below
    HANDLE m_mapping = nullptr;
    void* m_view = nullptr;
    HANDLE m_ownEvent = nullptr;        // set by the peer: data for this side
    HANDLE m_peerEvent = nullptr;       // set by this side: data for the peer
};

} // namespace dmq::transport

#endif // DMQ_WIN32_SHM_TRANSPORT_H
