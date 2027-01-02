#ifndef DMQ_DELEGATEMQ_CONFIG_DEFAULT_H
#define DMQ_DELEGATEMQ_CONFIG_DEFAULT_H

/// @file
/// @brief Default DelegateMQ library configuration.
///
/// To override, define DMQ_USER_CONFIG as a path to your own config header:
///   -DDMQ_USER_CONFIG="path/to/DelegateMQConfig.h"
/// Your config only needs to define the values you want to change.
/// Unset values fall back to these defaults via DelegateMQConfig_Default.h.

#ifndef DMQ_DEFAULT_DISPATCH_TIMEOUT
    #define DMQ_DEFAULT_DISPATCH_TIMEOUT    2       // seconds
#endif

#ifndef DMQ_THREAD_IDLE_INTERVAL
    #define DMQ_THREAD_IDLE_INTERVAL        100     // milliseconds; default for Thread::SetIdleHandler()
#endif

#ifndef DMQ_TIMER_STALL_TIMEOUT
    #define DMQ_TIMER_STALL_TIMEOUT         2000    // milliseconds; 0 = off. See TickSupervisor.h
#endif

#ifndef DMQ_STOP_FLUSH_TIMEOUT
    #define DMQ_STOP_FLUSH_TIMEOUT          2000    // milliseconds. See RemoteDispatcher::Stop()
#endif

#ifndef DMQ_HANG_TIMEOUT_MS
    #define DMQ_HANG_TIMEOUT_MS             30000   // milliseconds without progress; 0 = wait forever. See HangGuard.h
#endif

// RemoteDispatcher (extras/rpc): network thread queue capacity (FullPolicy::FAULT)
#ifndef DMQ_REMOTE_DISPATCHER_QUEUE_SIZE
    #define DMQ_REMOTE_DISPATCHER_QUEUE_SIZE        25
#endif

// RemoteDispatcher: how long (ms) the receive thread waits for a message's
// handler to run on the network thread; after that the message is lost (reported)
#ifndef DMQ_REMOTE_DISPATCHER_RECV_TIMEOUT_MS
    #define DMQ_REMOTE_DISPATCHER_RECV_TIMEOUT_MS   1000
#endif

// RemoteDispatcher: how often (ms) the network thread checks for ACK timeouts
#ifndef DMQ_REMOTE_DISPATCHER_POLL_INTERVAL_MS
    #define DMQ_REMOTE_DISPATCHER_POLL_INTERVAL_MS  100
#endif

// RemoteDispatcher: how long (ms) the receive thread waits after a failed Receive()
#ifndef DMQ_REMOTE_DISPATCHER_RECV_RETRY_MS
    #define DMQ_REMOTE_DISPATCHER_RECV_RETRY_MS     100
#endif

#ifndef DMQ_NODE_STOP_WAIT_TIMEOUT
    #define DMQ_NODE_STOP_WAIT_TIMEOUT      5000    // milliseconds. See NetworkNode::Stop(), LinkNode::Stop()
#endif

#ifndef DMQ_MAX_TIMER_EXPIRED
    #define DMQ_MAX_TIMER_EXPIRED           16
#endif

// dmq::util::IsrDelegate: posts it holds until IsrDelegates::ProcessAll()
#ifndef DMQ_ISR_DELEGATE_QUEUE_SIZE
    #define DMQ_ISR_DELEGATE_QUEUE_SIZE     8
#endif

#ifndef DMQ_SIGNAL_SBO_COUNT
    #define DMQ_SIGNAL_SBO_COUNT            8
#endif

#ifndef DMQ_DEFAULT_QUEUE_SIZE
    #define DMQ_DEFAULT_QUEUE_SIZE          20
#endif

// Stack size of each dmq::os::Thread on the RTOS ports, in each port's native unit.
#ifndef DMQ_FREERTOS_STACK_WORDS
    #define DMQ_FREERTOS_STACK_WORDS        4096    // StackType_t units: words, but bytes on ESP-IDF; dynamic stacks (SetStackMem() overrides)
#endif
#ifndef DMQ_THREADX_STACK_BYTES
    #define DMQ_THREADX_STACK_BYTES         2048
#endif
#ifndef DMQ_ZEPHYR_STACK_BYTES
    #define DMQ_ZEPHYR_STACK_BYTES          2048
#endif
#ifndef DMQ_CMSIS_RTOS2_STACK_BYTES
    #define DMQ_CMSIS_RTOS2_STACK_BYTES     2048
#endif
#ifndef DMQ_NUTTX_STACK_BYTES
    #define DMQ_NUTTX_STACK_BYTES           8192
#endif

// Default dmq::os::Thread priority on the RTOS ports (SetThreadPriority() overrides
// per thread).
#ifndef DMQ_FREERTOS_THREAD_PRIORITY
    #define DMQ_FREERTOS_THREAD_PRIORITY    -1      // -1: configMAX_PRIORITIES - 2
#endif
#ifndef DMQ_CMSIS_RTOS2_THREAD_PRIORITY
    #define DMQ_CMSIS_RTOS2_THREAD_PRIORITY 24      // osPriorityNormal
#endif
#ifndef DMQ_THREADX_THREAD_PRIORITY
    #define DMQ_THREADX_THREAD_PRIORITY     10      // 0 = highest
#endif
#ifndef DMQ_ZEPHYR_THREAD_PRIORITY
    #define DMQ_ZEPHYR_THREAD_PRIORITY      5       // passed to K_PRIO_PREEMPT()
#endif
#ifndef DMQ_NUTTX_THREAD_PRIORITY
    #define DMQ_NUTTX_THREAD_PRIORITY       100     // SCHED_FIFO
#endif

// dmq::Log() (extras/util/Log.h): the most detailed level compiled in (0 none,
// 1 errors, 2 + warnings, 3 + info, 4 + debug), and the longest line, in bytes
// with the terminating NUL; a longer line is truncated and counted.
#ifndef DMQ_LOG_LEVEL
    #define DMQ_LOG_LEVEL                   3
#endif
#ifndef DMQ_LOG_LINE_SIZE
    #define DMQ_LOG_LINE_SIZE               128
#endif

// dmq::ReportError() (extras/util/Error.h) RTOS per-task re-entrancy table:
// max concurrent tasks inside the global error handler at once (plus one
// separate slot for ISR / pre-scheduler callers with key == 0). Excess
// concurrent calls are skipped and counted (dmq::GetErrorSkippedCount()).
#ifndef DMQ_MAX_ACTIVE_ERROR_HANDLERS
    #define DMQ_MAX_ACTIVE_ERROR_HANDLERS   8
#endif

// dmq::util::ReplyScope (extras/util/ReplyToCaller.h) per-thread in-flight
// tracking table: max distinct threads simultaneously executing callbacks or
// cross-thread dispatches on a single ReplyScope.
#ifndef DMQ_REPLY_SCOPE_MAX_THREADS
    #define DMQ_REPLY_SCOPE_MAX_THREADS     8
#endif

// Native priority of each dmq::os::ThreadPriority band on the RTOS ports
// (Thread::SetPriority()). DMQ_PRIORITY_BAND_AUTO: the port spreads the bands
// across its own range (see port/os/common/ThreadPriority.h). The desktop ports
// ignore these.
#ifndef DMQ_PRIORITY_BAND_AUTO
    #define DMQ_PRIORITY_BAND_AUTO          (-2147483647 - 1)
#endif
#ifndef DMQ_PRIORITY_BAND_IDLE
    #define DMQ_PRIORITY_BAND_IDLE          DMQ_PRIORITY_BAND_AUTO
#endif
#ifndef DMQ_PRIORITY_BAND_LOWEST
    #define DMQ_PRIORITY_BAND_LOWEST        DMQ_PRIORITY_BAND_AUTO
#endif
#ifndef DMQ_PRIORITY_BAND_BELOW_NORMAL
    #define DMQ_PRIORITY_BAND_BELOW_NORMAL  DMQ_PRIORITY_BAND_AUTO
#endif
#ifndef DMQ_PRIORITY_BAND_NORMAL
    #define DMQ_PRIORITY_BAND_NORMAL        DMQ_PRIORITY_BAND_AUTO
#endif
#ifndef DMQ_PRIORITY_BAND_ABOVE_NORMAL
    #define DMQ_PRIORITY_BAND_ABOVE_NORMAL  DMQ_PRIORITY_BAND_AUTO
#endif
#ifndef DMQ_PRIORITY_BAND_HIGHEST
    #define DMQ_PRIORITY_BAND_HIGHEST       DMQ_PRIORITY_BAND_AUTO
#endif
#ifndef DMQ_PRIORITY_BAND_TIME_CRITICAL
    #define DMQ_PRIORITY_BAND_TIME_CRITICAL DMQ_PRIORITY_BAND_AUTO
#endif

// Fallback queue size (maxQueueSize == 0) for the desktop stdlib/Win32/POSIX/Qt Thread ports
// only. Unlike DMQ_DEFAULT_QUEUE_SIZE (sized for real RTOS RAM constraints), these
// ports back their queue with a plain std::deque, so maxQueueSize == 0 otherwise
// means genuinely unbounded growth if the destination thread is dead/stuck. This
// is a high-water-mark safety net, not a throughput limiter -- large enough to
// never interfere with normal desktop bursts, but bounded so a truly dead consumer
// hits a clear FullPolicy::FAULT instead of growing the heap without limit.
#ifndef DMQ_THREAD_DESKTOP_QUEUE_SIZE
    #define DMQ_THREAD_DESKTOP_QUEUE_SIZE   1000
#endif

// Max threads ThreadMonitor tracks.
#ifndef DMQ_MAX_MONITOR_THREADS
    #if defined(DMQ_MAX_WATCHDOG_THREADS)
        #define DMQ_MAX_MONITOR_THREADS     DMQ_MAX_WATCHDOG_THREADS
    #else
        #define DMQ_MAX_MONITOR_THREADS     16
    #endif
#endif

// ThreadMonitor publish period (ms) and its thread's queue size
#ifndef DMQ_THREAD_MONITOR_PERIOD_MS
    #define DMQ_THREAD_MONITOR_PERIOD_MS    2000
#endif
#ifndef DMQ_THREAD_MONITOR_QUEUE_SIZE
    #define DMQ_THREAD_MONITOR_QUEUE_SIZE   10
#endif

// A watched thread's queue wait (and Qt's heartbeat timer) is its watchdog timeout
// divided by this, so an idle thread refreshes its heartbeat this many times per
// timeout. At least 2.
#ifndef DMQ_WATCHDOG_HEARTBEAT_DIVISOR
    #define DMQ_WATCHDOG_HEARTBEAT_DIVISOR  4
#endif

// The tick the desktop ports (stdlib, Win32, POSIX, Qt) use for the shortest
// watchdog timeout, DMQ_WATCHDOG_HEARTBEAT_DIVISOR + 2 ticks (96 ms by default).
#ifndef DMQ_WATCHDOG_DESKTOP_TICK_MS
    #define DMQ_WATCHDOG_DESKTOP_TICK_MS    16
#endif

// Linux default FaultHandler(): seconds it waits for Enter before it ends the
// process, when stdin is a terminal (so a terminal wrapper's window stays open
// to read the report). 0: no wait.
#ifndef DMQ_FAULT_EXIT_WAIT_SEC
    #define DMQ_FAULT_EXIT_WAIT_SEC         60
#endif

// Max threads registered for dmq::ThisThread::GetCurrent() at once on RTOS ports
// (one per running dmq::os::Thread or custom IThread worker). Exceeding it faults.
#ifndef DMQ_MAX_CURRENT_THREADS
    #define DMQ_MAX_CURRENT_THREADS         16
#endif

// Duplicate-detection depth per sender and remote ID: a retry is caught only if
// fewer than this many newer messages on that ID arrived since the original
// (~4 msg/s per ID at the default 2 s ACK timeout).
#ifndef DMQ_SEQ_HISTORY_SIZE
    #define DMQ_SEQ_HISTORY_SIZE            8
#endif

// Duplicate-detection histories a Participant or RemoteDispatcher keeps, one per (sender node ID,
// remote ID) heard. When full, the least recently heard one is dropped; dropping
// one heard within DMQ_SEQ_HISTORY_EXPIRY_MS reports ERR_CAPACITY_EXCEEDED.
#ifndef DMQ_SEQ_HISTORY_MAX_KEYS
    #define DMQ_SEQ_HISTORY_MAX_KEYS        64
#endif

// How long a received sequence number counts toward duplicate detection. A real
// duplicate (a retry after a lost ACK) arrives within the sender's retry window;
// older entries are ignored so a restarted peer's reused numbers aren't dropped.
// Keep expiry < 65536 / (per-sender msg/s) so 16-bit sequence numbers do not wrap
// within the window.
#ifndef DMQ_SEQ_HISTORY_EXPIRY_MS
    #define DMQ_SEQ_HISTORY_EXPIRY_MS       ((DMQ_RETRY_MONITOR_MAX_RETRIES + 1) * DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC * 1000)
#endif

// This node's ID, sent in every DmqHeader (1-255). 0 = unset: receivers then
// track duplicates by remote ID alone, which is only correct with one sender
// per topic. Can be changed at run time with DmqHeader::SetLocalNodeId().
#ifndef DMQ_NODE_ID
    #define DMQ_NODE_ID                     0
#endif

#ifndef DMQ_MAX_PARTICIPANTS
    #define DMQ_MAX_PARTICIPANTS            8
#endif

#ifndef DMQ_TRANSPORT_MONITOR_MAX_PENDING
    #define DMQ_TRANSPORT_MONITOR_MAX_PENDING 100
#endif

// Expired messages TransportMonitor::Process() reports per pass (stack array)
#ifndef DMQ_TRANSPORT_MONITOR_BATCH_SIZE
    #define DMQ_TRANSPORT_MONITOR_BATCH_SIZE 16
#endif

// Largest serialized message (payload bytes, no header) a remote delegate can
// send: a ByteWriter fails (ERR_MESSAGE_TOO_LARGE) instead of growing past it.
// At most 65535 (the header's 16-bit length). Under DMQ_ALLOCATOR the buffer's
// block must fit the fixed-block allocator's largest (16 KB), so the default is
// smaller there.
#ifndef DMQ_MAX_MESSAGE_SIZE
    #ifdef DMQ_ALLOCATOR
        #define DMQ_MAX_MESSAGE_SIZE        4096
    #else
        #define DMQ_MAX_MESSAGE_SIZE        65535
    #endif
#endif

// UDP transports: datagram buffer size (header + payload; the embedded ones:
// lwIP, netconn, Zephyr, NetX) and receive timeouts (every UDP transport,
// desktop too). A PUB socket polls briefly for ACKs, so a node that drains
// several peers' ACKs in turn (NetworkNode) isn't held up; a SUB socket waits
// longer, returning RECEIVE_NO_DATA so its thread can check for exit. A thread
// that polls a SUB socket between other work needs SetRecvTimeout() shorter.
#ifndef DMQ_UDP_BUFFER_SIZE
    #define DMQ_UDP_BUFFER_SIZE             1500
#endif
#ifndef DMQ_UDP_PUB_RECV_TIMEOUT_MS
    #define DMQ_UDP_PUB_RECV_TIMEOUT_MS     2
#endif
#ifndef DMQ_UDP_SUB_RECV_TIMEOUT_MS
    #define DMQ_UDP_SUB_RECV_TIMEOUT_MS     2000
#endif

// TCP transports (ArmLwipTcpTransport, ZephyrTcpTransport, NetXTcpTransport,
// LinuxTcpTransport, Win32TcpTransport): frame buffer size (header + payload),
// max simultaneous SERVER clients (fixed-size slot array, zero heap), default
// Receive() timeout (wait for a frame to start), and how long a started frame
// may stall before the connection is dropped (TCP has no resync point after a
// partial frame). Desktop builds (Windows or Linux without an RTOS port)
// default to a buffer that holds the largest message and 16 clients; an RTOS,
// including its simulator on a PC (FreeRTOS POSIX, ThreadX Linux), keeps the
// MCU sizes. The two frame buffers are members of the transport: with the
// desktop defaults it is about 2 x (DMQ_MAX_MESSAGE_SIZE + 10) bytes (~131 KB),
// so create it on the heap or as a static, not on a small thread stack.
#if (defined(_WIN32) || defined(__linux__)) && !defined(__ZEPHYR__) && !defined(__NuttX__) && \
    !defined(DMQ_THREAD_FREERTOS) && !defined(DMQ_THREAD_THREADX) && !defined(DMQ_THREAD_ZEPHYR) && \
    !defined(DMQ_THREAD_CMSIS_RTOS2) && !defined(DMQ_THREAD_NUTTX)
    #define DMQ_TCP_DESKTOP_DEFAULTS
#endif
#ifndef DMQ_TCP_BUFFER_SIZE
    #ifdef DMQ_TCP_DESKTOP_DEFAULTS
        #define DMQ_TCP_BUFFER_SIZE         (DMQ_MAX_MESSAGE_SIZE + 10)
    #else
        #define DMQ_TCP_BUFFER_SIZE         1536
    #endif
#endif
#ifndef DMQ_TCP_MAX_CLIENTS
    #ifdef DMQ_TCP_DESKTOP_DEFAULTS
        #define DMQ_TCP_MAX_CLIENTS         16
    #else
        #define DMQ_TCP_MAX_CLIENTS         4
    #endif
#endif
#undef DMQ_TCP_DESKTOP_DEFAULTS
#ifndef DMQ_TCP_RECV_TIMEOUT_MS
    #define DMQ_TCP_RECV_TIMEOUT_MS         100
#endif
#ifndef DMQ_TCP_FRAME_TIMEOUT_MS
    #define DMQ_TCP_FRAME_TIMEOUT_MS        2000
#endif
// TCP transports: how long a frame may wait for room in the TCP send
// window. A peer that hasn't taken a frame in this long is treated as dead:
// the connection is shut down (a partly written frame can't be recovered).
#ifndef DMQ_TCP_SEND_TIMEOUT_MS
    #define DMQ_TCP_SEND_TIMEOUT_MS         2000
#endif
// TCP transports: TCP keepalive, off by default (0). With an idle time set,
// a silent peer is detected after IDLE + INTERVAL * COUNT seconds. lwIP needs
// LWIP_TCP_KEEPALIVE=1, Zephyr CONFIG_NET_TCP_KEEPALIVE=y, NetX
// NX_ENABLE_TCP_KEEPALIVE (NetX takes its timing from its own NX_TCP_KEEPALIVE_*).
// LinkNode::SetHeartbeat() detects a silent peer on any transport.
#ifndef DMQ_TCP_KEEPALIVE_IDLE_S
    #define DMQ_TCP_KEEPALIVE_IDLE_S        0
#endif
#ifndef DMQ_TCP_KEEPALIVE_INTERVAL_S
    #define DMQ_TCP_KEEPALIVE_INTERVAL_S    1
#endif
#ifndef DMQ_TCP_KEEPALIVE_COUNT
    #define DMQ_TCP_KEEPALIVE_COUNT         3
#endif

// NetX transports: datagrams NetX queues on a NetXUdpTransport socket before
// it drops new ones; connections NetX queues on a NetXTcpTransport SERVER's
// port before it refuses new ones; how long a NetXTcpTransport CLIENT's
// Create() waits to connect (SetConnectTimeout() changes it per transport).
#ifndef DMQ_NETX_UDP_QUEUE_MAX
    #define DMQ_NETX_UDP_QUEUE_MAX          5
#endif
#ifndef DMQ_NETX_TCP_LISTEN_QUEUE
    #define DMQ_NETX_TCP_LISTEN_QUEUE       5
#endif
#ifndef DMQ_NETX_TCP_CONNECT_TIMEOUT_MS
    #define DMQ_NETX_TCP_CONNECT_TIMEOUT_MS 2000
#endif

// Framed stream transports (FramedStreamTransport: Stm32UartTransport,
// SerialTransport, any UART/USB-CDC link): RX ring buffer bytes
// (IsrByteStream), max payload per frame, blocking transmit timeout per frame,
// the most it waits for the rest of a frame once its marker has arrived, and
// how long Receive() waits for a frame to start before returning
// RECEIVE_NO_DATA.
#ifndef DMQ_UART_RX_RING_SIZE
    #define DMQ_UART_RX_RING_SIZE           1024
#endif
#ifndef DMQ_UART_MAX_PAYLOAD
    #define DMQ_UART_MAX_PAYLOAD            512
#endif
#ifndef DMQ_UART_TX_TIMEOUT_MS
    #define DMQ_UART_TX_TIMEOUT_MS          500
#endif
#ifndef DMQ_UART_FRAME_TIMEOUT_MS
    #define DMQ_UART_FRAME_TIMEOUT_MS       100
#endif
#ifndef DMQ_UART_RECV_TIMEOUT_MS
    #define DMQ_UART_RECV_TIMEOUT_MS        100
#endif

// PC serial port transport (SerialTransport): max payload per frame (both
// ends must agree; an MCU peer's DMQ_UART_MAX_PAYLOAD must not exceed it).
#ifndef DMQ_SERIAL_MAX_PAYLOAD
    #define DMQ_SERIAL_MAX_PAYLOAD          4096
#endif

// Shared-memory ring transport (ShmRingTransport): slots per direction (a
// power of 2), max payload bytes per message (both sides must agree), and the
// most Receive() waits for data when an IShmSignal is set.
#ifndef DMQ_SHM_SLOT_COUNT
    #define DMQ_SHM_SLOT_COUNT              16
#endif
#ifndef DMQ_SHM_MAX_PAYLOAD
    #define DMQ_SHM_MAX_PAYLOAD             256
#endif
#ifndef DMQ_SHM_RECV_TIMEOUT_MS
    #define DMQ_SHM_RECV_TIMEOUT_MS         100
#endif

// OpenAMP / Linux RPMsg transports (OpenAmpRpmsgTransport, LinuxRpmsgTransport):
// max payload per datagram (default 486 = 512 - 16 RPMsg hdr - 10 DmqHeader),
// MCU RX ring slot count (power of 2, >= 2), and default Receive() timeout.
#ifndef DMQ_RPMSG_MAX_PAYLOAD
    #define DMQ_RPMSG_MAX_PAYLOAD           486
#endif
#ifndef DMQ_RPMSG_RX_SLOTS
    #define DMQ_RPMSG_RX_SLOTS              16
#endif
#ifndef DMQ_RPMSG_RECV_TIMEOUT_MS
    #define DMQ_RPMSG_RECV_TIMEOUT_MS       100
#endif
// LinuxRpmsgTransport::Send(): the most it waits for room in a full vring
#ifndef DMQ_RPMSG_SEND_TIMEOUT_MS
    #define DMQ_RPMSG_SEND_TIMEOUT_MS       100
#endif

// CAN / ISO-TP transport (IsoTpTransport): max payload per message (up to
// 4085 = 4095 - 10 DmqHeader for 12-bit ISO 15765-2 length), Receive() timeout,
// Flow Control (N_Bs) & Consecutive Frame (N_Cr) timeouts, block size (BS), and
// minimum separation time (STmin).
#ifndef DMQ_CAN_MAX_PAYLOAD
    #define DMQ_CAN_MAX_PAYLOAD             512
#endif
#ifndef DMQ_CAN_RECV_TIMEOUT_MS
    #define DMQ_CAN_RECV_TIMEOUT_MS         100
#endif
#ifndef DMQ_CAN_FC_TIMEOUT_MS
    #define DMQ_CAN_FC_TIMEOUT_MS           1000
#endif
#ifndef DMQ_CAN_CF_TIMEOUT_MS
    #define DMQ_CAN_CF_TIMEOUT_MS           1000
#endif
#ifndef DMQ_CAN_BLOCK_SIZE
    #define DMQ_CAN_BLOCK_SIZE              8
#endif
#ifndef DMQ_CAN_STMIN_MS
    #define DMQ_CAN_STMIN_MS                0
#endif
// Completed messages an IsoTpTransport holds for Receive() (at least 2: a
// Send() waiting for Flow Control and Receive() can each complete one).
// Each slot is DMQ_CAN_MAX_PAYLOAD + 10 bytes. While it is full, a new
// multi-frame message is held with Flow Control WAIT.
#ifndef DMQ_CAN_RX_QUEUE_DEPTH
    #define DMQ_CAN_RX_QUEUE_DEPTH          2
#endif
// ISO-TP N_WFTmax: consecutive Flow Control WAIT frames a Send() accepts
// before giving up (CAN_ERR_FC_TIMEOUT), and that a receiver with a full
// queue sends before refusing with OVFLW. 0..255.
#ifndef DMQ_CAN_MAX_WAIT_FRAMES
    #define DMQ_CAN_MAX_WAIT_FRAMES         10
#endif
// CAN bus adapters (Stm32FdcanBus, Stm32BxcanBus, Esp32TwaiBus, SocketCanBus):
// how long SendFrame() waits for a free hardware TX mailbox / queue slot.
#ifndef DMQ_CAN_TX_TIMEOUT_MS
    #define DMQ_CAN_TX_TIMEOUT_MS           20
#endif
// RX frames buffered per STM32 CAN adapter (ISR to task) and per
// CanLoopbackDemux endpoint. Power of 2; a full ring drops and counts.
#ifndef DMQ_CAN_RX_SLOTS
    #define DMQ_CAN_RX_SLOTS                32
#endif

// Maximum number of distinct fixed-block allocator buckets (heap-blocks mode only).
// Each unique power-of-two allocation size gets one bucket. Most applications use
// 8-12 distinct sizes; raise this only if xallocator's ASSERT fires at runtime.
#ifndef DMQ_XALLOCATOR_MAX_ALLOCATORS
    #define DMQ_XALLOCATOR_MAX_ALLOCATORS   15
#endif

// Static pools (DMQ_ALLOCATOR with DMQ_XALLOCATOR_STATIC_POOLS defined): blocks of
// each size (header included, a power of two) in static memory; the heap is never
// used. 0: no pool for that size, and an allocation of it faults. Size them with
// xalloc_print_pool_config() after running under the heaviest load.
#ifndef DMQ_XALLOC_POOL_16
    #define DMQ_XALLOC_POOL_16     0
#endif
#ifndef DMQ_XALLOC_POOL_32
    #define DMQ_XALLOC_POOL_32     0
#endif
#ifndef DMQ_XALLOC_POOL_64
    #define DMQ_XALLOC_POOL_64     0
#endif
#ifndef DMQ_XALLOC_POOL_128
    #define DMQ_XALLOC_POOL_128    0
#endif
#ifndef DMQ_XALLOC_POOL_256
    #define DMQ_XALLOC_POOL_256    0
#endif
#ifndef DMQ_XALLOC_POOL_512
    #define DMQ_XALLOC_POOL_512    0
#endif
#ifndef DMQ_XALLOC_POOL_1024
    #define DMQ_XALLOC_POOL_1024   0
#endif
#ifndef DMQ_XALLOC_POOL_2048
    #define DMQ_XALLOC_POOL_2048   0
#endif
#ifndef DMQ_XALLOC_POOL_4096
    #define DMQ_XALLOC_POOL_4096   0
#endif
#ifndef DMQ_XALLOC_POOL_8192
    #define DMQ_XALLOC_POOL_8192   0
#endif
#ifndef DMQ_XALLOC_POOL_16384
    #define DMQ_XALLOC_POOL_16384  0
#endif

// Default max remote peers per NetworkNode instance (fixed allocation).
// Override per-instantiation via NetworkNode's MaxPeers template parameter.
#ifndef DMQ_NETWORK_NODE_MAX_PEERS
    #define DMQ_NETWORK_NODE_MAX_PEERS      4
#endif

// Default max in- or out-topics per NetworkNode/LinkNode instance (fixed allocation).
// Override per-instantiation via the MaxTopics template parameter.
#ifndef DMQ_NETWORK_NODE_MAX_TOPICS
    #define DMQ_NETWORK_NODE_MAX_TOPICS         16
#endif

// Interval (ms) between TransportMonitor::Process() sweeps in NetworkNode.
#ifndef DMQ_NETWORK_NODE_MONITOR_PERIOD_MS
    #define DMQ_NETWORK_NODE_MONITOR_PERIOD_MS  100
#endif

// Default NetworkNode::Start() receive-thread watchdog timeout (ms); 0 = none.
#ifndef DMQ_NETWORK_NODE_WATCHDOG_MS
    #define DMQ_NETWORK_NODE_WATCHDOG_MS        30000
#endif

// Default NetworkNode::Start() receive poll interval (ms).
#ifndef DMQ_NETWORK_NODE_TICK_PERIOD_MS
    #define DMQ_NETWORK_NODE_TICK_PERIOD_MS     10
#endif

// NetworkNode receive thread's message queue capacity (FullPolicy::FAULT).
#ifndef DMQ_NETWORK_NODE_QUEUE_SIZE
    #define DMQ_NETWORK_NODE_QUEUE_SIZE         100
#endif

// Default interval (ms) between TransportMonitor::Process() and ServiceLink
// timeout sweeps in LinkNode (overridable per Start() call).
#ifndef DMQ_LINK_NODE_MONITOR_PERIOD_MS
    #define DMQ_LINK_NODE_MONITOR_PERIOD_MS     100
#endif

// Default receive poll interval (ms) in LinkNode RecvMode::INTERNAL_THREAD
// (overridable per Start() call).
#ifndef DMQ_LINK_NODE_RECV_POLL_PERIOD_MS
    #define DMQ_LINK_NODE_RECV_POLL_PERIOD_MS   5
#endif

// ServiceLink (request/reply): requests in flight at once per link; a request
// past it fails with RequestStatus::TABLE_FULL. Each takes a dmq::Semaphore.
#ifndef DMQ_SERVICE_MAX_PENDING
    #define DMQ_SERVICE_MAX_PENDING         8
#endif

// ServiceLink: services (AddService()) per link
#ifndef DMQ_SERVICE_MAX_SERVICES
    #define DMQ_SERVICE_MAX_SERVICES        8
#endif

// ServiceLink: routes (AddRoute(), one per peer) per link
#ifndef DMQ_SERVICE_MAX_ROUTES
    #define DMQ_SERVICE_MAX_ROUTES          4
#endif

// Default SpyReporter send queue: DataBus messages waiting to go to dmq-spy.
// When it's full, new ones are dropped (counted, reported by
// SpyReporter::OnDropped). Override per instance via SpyReporter's constructor.
#ifndef DMQ_SPY_REPORTER_QUEUE_SIZE
    #define DMQ_SPY_REPORTER_QUEUE_SIZE       64
#endif

// Default NodeReporter send queue: heartbeat ticks and thread statistics
// waiting to go to dmq-monitor / dmq-thread. When it's full, new ones are
// dropped (counted, reported by NodeReporter::OnDropped). Override per
// instance via NodeReporter's constructor.
#ifndef DMQ_NODE_REPORTER_QUEUE_SIZE
    #define DMQ_NODE_REPORTER_QUEUE_SIZE      16
#endif

// Signal connections NodeReporter::Watch() can hold: a NetworkNode takes 4,
// a TransportMonitor 3, a RetryMonitor 1. Exceeding it faults.
#ifndef DMQ_NODE_REPORTER_MAX_WATCHES
    #define DMQ_NODE_REPORTER_MAX_WATCHES     16
#endif

// Default NodeReporter heartbeat period (ms): how often a node sends its
// heartbeat and health counters to dmq-monitor. Override per instance via
// NodeReporter::Start().
#ifndef DMQ_NODE_REPORTER_HEARTBEAT_MS
    #define DMQ_NODE_REPORTER_HEARTBEAT_MS    1000
#endif

// Max messages drained per NetworkNode::ReceiverThread() tick (applies to both
// the incoming-message drain and the per-peer ACK drain).
#ifndef DMQ_NETWORK_NODE_MAX_WORK
    #define DMQ_NETWORK_NODE_MAX_WORK       20
#endif

// Default number of retries before RetryMonitor gives up on an unacknowledged message.
#ifndef DMQ_RETRY_MONITOR_MAX_RETRIES
    #define DMQ_RETRY_MONITOR_MAX_RETRIES   3
#endif

// Default per-message ACK timeout (seconds) for TransportMonitor.
#ifndef DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC
    #define DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC 2
#endif

// serialize (msg_serialize.h, DMQ_SERIALIZE_SERIALIZE) limits. Longer strings or
// larger containers fail with STRING_TOO_LONG / CONTAINER_TOO_MANY, on write and
// on read. Both must be <= 65535 (16-bit length field on the wire).
#ifndef DMQ_SERIALIZE_MAX_STRING_SIZE
    #define DMQ_SERIALIZE_MAX_STRING_SIZE   1024
#endif
#ifndef DMQ_SERIALIZE_MAX_CONTAINER_SIZE
    #define DMQ_SERIALIZE_MAX_CONTAINER_SIZE 64
#endif
// Max depth of serialize::I objects nested inside each other (NESTING_TOO_DEEP beyond).
#ifndef DMQ_SERIALIZE_MAX_NESTING
    #define DMQ_SERIALIZE_MAX_NESTING       5
#endif

#endif // DMQ_DELEGATEMQ_CONFIG_DEFAULT_H
