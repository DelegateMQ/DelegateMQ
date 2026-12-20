#ifndef DMQ_LINUX_SHM_TRANSPORT_H
#define DMQ_LINUX_SHM_TRANSPORT_H

/// @file LinuxShmTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief Shared-memory transport between two processes on one Linux machine:
/// a ShmRingTransport over a POSIX shared-memory object, woken by named
/// semaphores.
///
/// @details
/// - **Region:** `/dmq-shm-<name>` (`/dev/shm/dmq-shm-<name>`) holding the
///   ShmControlBlock. Side A creates it (or reuses one left behind) and
///   initializes it; side B opens it and fails until side A has.
/// - **Wake-up:** two named semaphores, `/dmq-shm-<name>-a` (data for side A) and
///   `-b` (data for side B). Send() posts the peer's; a Receive() that finds its
///   ring empty waits on its own for up to the receive timeout. A post before the
///   wait is kept by the semaphore, so no wake-up is lost. Send() posts only when
///   the count is 0, so it stays small when the receiver polls instead of waiting.
/// - **Names on disk:** the last side to Close() unlinks the three names. A
///   process that crashes leaves them in /dev/shm; the next side A reuses them,
///   and `Remove()` deletes them.
/// - **Liveness:** side A records its process ID in the region. Side B attaches
///   only while that process is alive, so a region a crashed run left behind
///   isn't mistaken for a live peer; and a second side A fails while the first
///   is alive instead of resetting its rings, whatever layout either was built
///   with.
/// - Both processes must build with the same DMQ_SHM_SLOT_COUNT / DMQ_SHM_MAX_PAYLOAD
///   (or template arguments); side B's Create() fails on a mismatch.
/// - Start side A first, and don't restart it while side B runs: side A's
///   Create() empties the rings. Side B may close and reopen freely.
/// - Objects are created mode 0600: other users can't open them.
///
/// @code
///   dmq::transport::LinuxShmTransport<> a;   // process 1
///   a.Create("demo", dmq::transport::LinuxShmTransport<>::Side::A);
///   dmq::transport::LinuxShmTransport<> b;   // process 2, after process 1
///   while (b.Create("demo", dmq::transport::LinuxShmTransport<>::Side::B) != 0) usleep(100000);
/// @endcode
///
/// @note Desktop-only (POSIX API, Linux), not included by DelegateMQ.h: include
/// this header. Links with -lrt on glibc older than 2.34.

#if !defined(__linux__)
#error "LinuxShmTransport.h is for Linux; on Windows use Win32ShmTransport.h"
#endif

#include "delegate-mq/port/transport/shm-ring/ShmRingTransport.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <new>
#include <semaphore.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace dmq::transport {

template <size_t SlotCount = dmq::SHM_SLOT_COUNT, size_t MaxPayload = dmq::SHM_MAX_PAYLOAD>
class LinuxShmTransport : public ShmRingTransport<SlotCount, MaxPayload>, private IShmSignal
{
    using Base = ShmRingTransport<SlotCount, MaxPayload>;

public:
    using typename Base::ControlBlock;
    using typename Base::Side;

    LinuxShmTransport() = default;
    ~LinuxShmTransport() override { Close(); }

    /// @brief Open this side of the link named `name`.
    /// @param[in] name Link name shared by both processes (letters, digits, '-', '_').
    /// @param[in] side Side::A creates and initializes the region; Side::B opens it.
    /// @return 0 on success; -1 on failure (side B: side A not up yet, or built
    /// with another layout, so retry; side A: another live side A holds the link).
    int Create(const char* name, Side side)
    {
        Close();
        const std::lock_guard<std::mutex> lock(m_osMutex);
        if (!name || !*name)
            return -1;
        if (!MakeName(m_shmName, name, "") || !MakeName(m_semA, name, "-a") || !MakeName(m_semB, name, "-b"))
            return -1;

        const size_t size = sizeof(ControlBlock);
        const bool isA = (side == Side::A);
        m_side = side;
        const int fd = isA ? shm_open(m_shmName, O_CREAT | O_RDWR, 0600) : shm_open(m_shmName, O_RDWR, 0);
        if (fd < 0)
            return FailLocked(false);

        // Side A sizes a new object (an existing one has the same size: same
        // build). Side B: side A may not have sized it yet.
        struct stat st{};
        const bool statOk = fstat(fd, &st) == 0;
        if (isA && (!statOk || HeldByLiveA(fd, st.st_size))) {
            // Another side A, of this build or another, is using the region
            // (checked before it is resized or reset), or it can't be told:
            // fail rather than risk wiping a live one
            close(fd);
            return FailLocked(false);
        }
        bool sized = statOk && static_cast<size_t>(st.st_size) >= size;
        if (isA && !sized)
            sized = ftruncate(fd, static_cast<off_t>(size)) == 0;
        void* view = sized ? mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
        close(fd);      // the mapping keeps the object
        if (view == MAP_FAILED)
            return FailLocked(false);
        m_view = view;

        ControlBlock* existing = static_cast<ControlBlock*>(view);
        if (!isA) {
            // A region a crashed side A left behind still looks initialized
            if (!existing->IsCompatible() || !IsAlive(existing->ownerA.load(std::memory_order_acquire)))
                return FailLocked(false);
        }

        // Side A constructs the block (Base::Create() then Init()s it); side B uses side A's
        ControlBlock* block = isA ? new (view) ControlBlock() : existing;

        if (isA) {
            m_ownSem = sem_open(m_semA, O_CREAT, 0600, 0);
            m_peerSem = sem_open(m_semB, O_CREAT, 0600, 0);
        }
        else {
            m_ownSem = sem_open(m_semB, 0);
            m_peerSem = sem_open(m_semA, 0);
        }
        if (m_ownSem == SEM_FAILED || m_peerSem == SEM_FAILED)
            return FailLocked(isA);     // side A: remove what it created

        if (isA) {
            // Reused semaphores may hold counts from an earlier run
            while (sem_trywait(m_ownSem) == 0) {}
            while (sem_trywait(m_peerSem) == 0) {}
        }

        // Side A records its process ID before marking the block initialized
        m_waitErrLatched = false;
        if (Base::CreateOwned(*block, side, this, isA ? static_cast<uint32_t>(getpid()) : 0u) != 0)
            return FailLocked(isA);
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


    /// @brief Close this side and release its resources. The last side to close
    /// unlinks the names. Safe to call more than once, from any thread.
    /// @note Waits for a Receive() in progress on another thread (up to the
    /// receive timeout).
    void Close()
    {
        const std::lock_guard<std::mutex> lock(m_osMutex);
        CloseLocked();
    }

    /// @brief Remove the names a crashed process left behind. Only while no
    /// process uses the link.
    static void Remove(const char* name)
    {
        if (!name || !*name)
            return;
        char buf[MAX_NAME];
        if (MakeName(buf, name, "")) shm_unlink(buf);
        if (MakeName(buf, name, "-a")) sem_unlink(buf);
        if (MakeName(buf, name, "-b")) sem_unlink(buf);
    }

private:
    static constexpr size_t MAX_NAME = 128;

    static bool MakeName(char* out, const char* name, const char* suffix)
    {
        const int n = snprintf(out, MAX_NAME, "/dmq-shm-%s%s", name, suffix);
        return n > 0 && n < static_cast<int>(MAX_NAME);
    }

    /// True if the object behind `fd` (`size` bytes) holds a block a live side
    /// A initialized, or if that can't be read (fail closed). Reads only the
    /// header, whose offsets don't depend on the layout, from the first page.
    static bool HeldByLiveA(int fd, off_t size)
    {
        // magic, version, slotCount, maxPayload, readyA, readyB, ownerA
        constexpr off_t HEADER_BYTES = static_cast<off_t>(7u * sizeof(uint32_t));
        if (size < HEADER_BYTES)
            return false;   // new (empty) or too short to hold a block
        const long page = sysconf(_SC_PAGESIZE);
        const size_t probe = page > 0 ? static_cast<size_t>(page) : 4096u;
        void* p = mmap(nullptr, probe, PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED)
            return true;    // can't tell: don't resize or reset it
        const ControlBlock* b = static_cast<const ControlBlock*>(p);
        const bool live = b->magic.load(std::memory_order_acquire) == ControlBlock::MAGIC &&
                          IsAlive(b->ownerA.load(std::memory_order_acquire));
        munmap(p, probe);
        return live;
    }

    /// True if process `pid` exists (EPERM: exists, owned by another user)
    /// @note Only the process ID is checked: a side A that crashed reads as
    /// alive while it is an unreaped zombie, or once another process reuses
    /// its ID. Close side B (the last one out unlinks the region) to recover.
    static bool IsAlive(uint32_t pid)
    {
        const pid_t p = static_cast<pid_t>(pid);
        if (p <= 0)
            return false;   // 0: unknown; negative would probe a process group (-1: every process)
        return kill(p, 0) == 0 || errno == EPERM;
    }

    void CloseLocked()
    {
        const bool wasOpen = Base::IsOpen();
        Base::Close();      // clears this side's ready flag, seq_cst
        bool peerOpen = false;
        if (wasOpen && m_view) {
            ControlBlock* block = static_cast<ControlBlock*>(m_view);
            if (m_side == Side::A)
                block->ownerA.store(0, std::memory_order_release);
            // seq_cst, after our flag's seq_cst store: if both sides close at
            // once, at least one sees the other closed and unlinks
            peerOpen = (m_side == Side::A ? block->readyB : block->readyA).load(std::memory_order_seq_cst) != 0;
        }
        ReleaseLocked();
        if (wasOpen && !peerOpen)
            UnlinkLocked();
    }

    void ReleaseLocked()
    {
        if (m_view) { munmap(m_view, sizeof(ControlBlock)); m_view = nullptr; }
        if (m_ownSem != SEM_FAILED) { sem_close(m_ownSem); m_ownSem = SEM_FAILED; }
        if (m_peerSem != SEM_FAILED) { sem_close(m_peerSem); m_peerSem = SEM_FAILED; }
    }

    void UnlinkLocked()
    {
        shm_unlink(m_shmName);
        sem_unlink(m_semA);
        sem_unlink(m_semB);
    }

    /// Create() failed. Nothing is open yet; side A removes the names it set up
    /// once it owns the region (side B never removes side A's names).
    int FailLocked(bool unlink)
    {
        Base::Close();
        ReleaseLocked();
        if (unlink)
            UnlinkLocked();
        return -1;
    }

    // IShmSignal
    void NotifyPeer() override
    {
        // The head store must be visible before the count is read: release
        // alone allows the read to move ahead of it (store-load), so a waiter
        // could take a stale count, still see the ring empty, and miss this
        // message until its next wait.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        int value = 0;
        if (sem_getvalue(m_peerSem, &value) != 0 || value <= 0)
            sem_post(m_peerSem);
    }

    bool WaitForData(std::chrono::milliseconds timeout) override
    {
        const long long ms = timeout.count() < 0 ? 0 : static_cast<long long>(timeout.count());
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 30))
        // CLOCK_MONOTONIC: unaffected by wall-clock changes
        const clockid_t clock = CLOCK_MONOTONIC;
#else
        const clockid_t clock = CLOCK_REALTIME;
#endif
        timespec ts{};
        clock_gettime(clock, &ts);
        const long long ns = static_cast<long long>(ts.tv_nsec) + ms * 1000000LL;
        ts.tv_sec += static_cast<time_t>(ns / 1000000000LL);
        ts.tv_nsec = static_cast<long>(ns % 1000000000LL);
        for (;;) {
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 30))
            const int rc = sem_clockwait(m_ownSem, clock, &ts);
#else
            const int rc = sem_timedwait(m_ownSem, &ts);
#endif
            if (rc == 0) {
                m_waitErrLatched = false;
                return true;
            }
            if (errno == ETIMEDOUT) {
                m_waitErrLatched = false;
                return false;
            }
            if (errno != EINTR) {
                WaitFailed(static_cast<uint32_t>(errno), std::chrono::milliseconds(ms));
                return false;
            }
        }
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

    static constexpr const char* NAME = "LinuxShmTransport";

    std::atomic<uint32_t> m_waitErr{ 0u };   // a failed wait's errno, for Receive() to report
    bool m_waitErrLatched = false;           // reported this run of failures (receive lock)
    std::mutex m_osMutex;               // Create()/Close(): the OS resources below
    void* m_view = nullptr;
    sem_t* m_ownSem = SEM_FAILED;       // posted by the peer: data for this side
    sem_t* m_peerSem = SEM_FAILED;      // posted by this side: data for the peer
    Side m_side = Side::A;
    char m_shmName[MAX_NAME] = {};
    char m_semA[MAX_NAME] = {};
    char m_semB[MAX_NAME] = {};
};

} // namespace dmq::transport

#endif // DMQ_LINUX_SHM_TRANSPORT_H
