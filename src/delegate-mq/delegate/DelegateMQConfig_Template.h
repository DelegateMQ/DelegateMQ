#ifndef DMQ_DELEGATEMQ_CONFIG_H
#define DMQ_DELEGATEMQ_CONFIG_H

/// @file
/// @brief User configuration for the DelegateMQ library.
///
/// Copy this file to your project as DelegateMQConfig.h. It is picked up
/// automatically when its directory is on the include path, or point the
/// compiler at it explicitly: -DDMQ_USER_CONFIG="DelegateMQConfig.h"
///
/// Only define the values you want to change; any omitted values
/// fall back to the defaults in DelegateMQConfig_Default.h.

// --- Port and option selection (builds without CMake) ---
// Without CMake, choose ports and options here instead of with -D flags.
// Anything left undefined is auto-selected (see delegate/DelegateSelect.h):
// stdlib threads, the built-in serializer and UDP on Windows/Linux, nothing
// on bare metal. With CMake, set DMQ_THREAD etc. in CMake instead and leave
// these commented out; defining a second port here is a compile error.
//
// #define DMQ_THREAD_FREERTOS          // or DMQ_THREAD_STDLIB, _WIN32, _POSIX, _THREADX,
//                                      //    _ZEPHYR, _CMSIS_RTOS2, _NUTTX, _QT, _NONE
// #define DMQ_SERIALIZE_NONE           // or DMQ_SERIALIZE_SERIALIZE, _MSGPACK, ...
// #define DMQ_TRANSPORT_NONE           // or DMQ_TRANSPORT_STM32_UART, _ARM_LWIP_UDP, ...
// #define DMQ_ALLOCATOR                // fixed-block allocator instead of the heap
// #define DMQ_ASSERTS                  // FaultHandler() instead of exceptions
// #define DMQ_DATABUS                  // DataBus on an RTOS (desktop default is on;
// #define DMQ_DATABUS_OFF              //    DMQ_DATABUS_OFF turns it off there)
// #define DMQ_CUSTOM_FAULT_HANDLER     // application defines FaultHandler()/WatchdogHandler()
//                                      //    itself; port/fault/Fault.cpp compiles to nothing
// #define DMQ_CRC16_NO_TABLE           // framed-stream CRC-16 by loop: 512 bytes less flash, slower

/// Timeout (seconds) used by the TIMEOUT queue-full policy on all threads.
#define DMQ_DEFAULT_DISPATCH_TIMEOUT    2

/// Default quiet time (milliseconds) before a Thread's idle handler runs, and
/// between calls while the queue stays empty. See Thread::SetIdleHandler().
#define DMQ_THREAD_IDLE_INTERVAL        100

/// How long (milliseconds) a NetworkNode's or LinkNode's timer tick may stop
/// arriving before the node reports TIMER/NOT_DRIVEN: nothing is calling
/// Timer::ProcessTimers(), or its caller is blocked. 0 turns the check off.
#define DMQ_TIMER_STALL_TIMEOUT         2000

/// How long (milliseconds) RemoteDispatcher::Stop() waits for sends already
/// queued on its network thread before it closes the transports anyway. A send
/// still queued after that fails on the closed transport and is reported as a
/// delivery failure.
#define DMQ_STOP_FLUSH_TIMEOUT          2000

/// How long (milliseconds) a wait the library can't safely abandon may go
/// without progress before it faults: a thread's start and exit, a drain of
/// its queue, a Stop() waiting for calls in progress on other threads. Past
/// it, the wait reports ThreadError::WAIT_HUNG (aux = dmq::HangWait, name =
/// the thread or component), logs, then calls FaultHandler(), instead of
/// hanging silently. Progress (the other thread finishing a message) restarts
/// it, so a long drain that keeps moving never faults. 0 waits forever, for
/// example while stepping through a shutdown in a debugger.
#define DMQ_HANG_TIMEOUT_MS             30000

/// RemoteDispatcher's network thread message queue capacity. A full queue
/// faults (FullPolicy::FAULT): size it for the calls the application marshals
/// to GetThread() at once, plus one per thread blocked in RemoteInvokeWait().
#define DMQ_REMOTE_DISPATCHER_QUEUE_SIZE        25

/// How long (milliseconds) RemoteDispatcher's receive thread waits for a
/// received message's handler to finish on the network thread. A message still
/// waiting after that is lost and reported (ERR_DISPATCH). The wait is what
/// keeps a slow handler from piling up received messages.
#define DMQ_REMOTE_DISPATCHER_RECV_TIMEOUT_MS   1000

/// How often (milliseconds) RemoteDispatcher's network thread checks for ACK
/// timeouts. A TIMEOUT can be reported up to this late.
#define DMQ_REMOTE_DISPATCHER_POLL_INTERVAL_MS  100

/// How long (milliseconds) RemoteDispatcher's receive thread waits after a
/// failed Receive() before calling it again, so a transport that fails at once
/// (a closed socket) doesn't spin the thread. Only the first failure of a run
/// is reported.
#define DMQ_REMOTE_DISPATCHER_RECV_RETRY_MS     100

/// How long (milliseconds) a NetworkNode's or LinkNode's Stop() waits for a
/// Stop() (or a NetworkNode's Start() or AddPeer()) already running on another
/// thread to finish. It gives up, reporting RELIABILITY/STOP_WAIT_TIMEOUT,
/// rather than deadlock when it runs in a handler that the other Stop() waits
/// for. Destroying the node after a Stop() that gave up is unsafe: that
/// operation still uses it.
#define DMQ_NODE_STOP_WAIT_TIMEOUT      5000

/// Max timers processed in one tick without heap allocation.
#define DMQ_MAX_TIMER_EXPIRED           16

/// dmq::util::IsrDelegate: default number of posts it holds until
/// IsrDelegates::ProcessAll() takes them; a post to a full one is dropped.
#define DMQ_ISR_DELEGATE_QUEUE_SIZE     8

/// Signal Small-Buffer Optimization count.
/// Signals with <= this many subscribers are invoked without heap allocation.
#define DMQ_SIGNAL_SBO_COUNT            8

/// Default internal message queue depth (maxQueueSize == 0) for the RTOS
/// dmq::os::Thread ports (FreeRTOS, Zephyr, ThreadX, CMSIS-RTOS2, NuttX), where
/// the backing queue primitive requires a fixed capacity at creation.
#define DMQ_DEFAULT_QUEUE_SIZE          20

/// Stack size of each dmq::os::Thread on the RTOS ports, in each port's native
/// unit. FreeRTOS counts StackType_t units (words on mainline FreeRTOS, but bytes
/// on ESP-IDF, where StackType_t is uint8_t: 4096 is 16 KB on an STM32 and 4 KB on
/// an ESP32) and applies to dynamically allocated stacks
/// (FreeRTOSThread::SetStackMem() supplies a static stack instead); the others
/// count bytes.
#define DMQ_FREERTOS_STACK_WORDS        4096
#define DMQ_THREADX_STACK_BYTES         2048
#define DMQ_ZEPHYR_STACK_BYTES          2048
#define DMQ_CMSIS_RTOS2_STACK_BYTES     2048
#define DMQ_NUTTX_STACK_BYTES           8192

/// dmq::HighResClock on FreeRTOS and ThreadX on ARM Cortex-M adds SysTick's
/// progress through the current tick to the tick count, assuming SysTick is the
/// kernel tick (the default). If the kernel ticks from another timer, define
/// this: HighResClock then has tick resolution. See SysTickInterpolation.h.
// #define DMQ_NO_SYSTICK_INTERPOLATION

/// Default dmq::os::Thread priority on the RTOS ports. SetThreadPriority()
/// overrides it per thread. FreeRTOS: 0 to configMAX_PRIORITIES - 1, higher is
/// more urgent; -1 (the default) is configMAX_PRIORITIES - 2, near the top
/// (23 on ESP-IDF, level with its WiFi task). CMSIS-RTOS2: an osPriority_t
/// value, 24 is osPriorityNormal. ThreadX: 0 is highest. Zephyr: passed to
/// K_PRIO_PREEMPT(). NuttX: SCHED_FIFO priority.
#define DMQ_FREERTOS_THREAD_PRIORITY    -1
#define DMQ_CMSIS_RTOS2_THREAD_PRIORITY 24
#define DMQ_THREADX_THREAD_PRIORITY     10
#define DMQ_ZEPHYR_THREAD_PRIORITY      5
#define DMQ_NUTTX_THREAD_PRIORITY       100

/// dmq::Log() and DMQ_LOG_ERR/WRN/INF/DBG (extras/util/Log.h): the most detailed
/// level compiled in: 0 none, 1 errors, 2 adds warnings, 3 info, 4 debug. Lines
/// above it cost no code or flash. Nothing is printed until the app sets a
/// handler with dmq::SetLogHandler().
#define DMQ_LOG_LEVEL                   3

/// Longest log line, in bytes with the terminating NUL. It is formatted on the
/// calling thread's stack; a longer line is truncated and counted
/// (dmq::GetLogTruncatedCount()).
#define DMQ_LOG_LINE_SIZE               128

/// RTOS per-task re-entrancy table size for dmq::ReportError()
/// (extras/util/Error.h): max concurrent RTOS tasks inside the global error
/// handler at once (plus one separate slot for ISR / pre-scheduler callers).
/// Additional concurrent calls are skipped and counted (GetErrorSkippedCount()).
#define DMQ_MAX_ACTIVE_ERROR_HANDLERS   8

/// Per-thread in-flight tracking table size for dmq::util::ReplyScope
/// (extras/util/ReplyToCaller.h): max distinct threads simultaneously executing
/// callbacks or cross-thread dispatches on one ReplyScope.
#define DMQ_REPLY_SCOPE_MAX_THREADS     8

/// Native priority of each dmq::os::ThreadPriority band (Thread::SetPriority()) on
/// the RTOS ports. Left undefined, the port spreads the seven bands across its
/// own range (FreeRTOS: 0 to configMAX_PRIORITIES-1; ThreadX: TX_MAX_PRIORITIES-1
/// to 0; Zephyr: the preemptible priorities; CMSIS-RTOS2: osPriorityLow to
/// osPriorityRealtime; NuttX: around SCHED_PRIORITY_DEFAULT). Set one to place a
/// band around fixed kernel or vendor tasks, e.g. keep HIGHEST below an ESP-IDF
/// Wi-Fi task. Values are the port's native numbers (ThreadX and Zephyr: lower is
/// more urgent); the bands must stay in order, or SetPriority() faults. A step
/// (SetPriority(band, step)) moves within a band, never onto the next one. The
/// desktop ports ignore these.
// #define DMQ_PRIORITY_BAND_IDLE          1
// #define DMQ_PRIORITY_BAND_LOWEST        4
// #define DMQ_PRIORITY_BAND_BELOW_NORMAL  8
// #define DMQ_PRIORITY_BAND_NORMAL        12
// #define DMQ_PRIORITY_BAND_ABOVE_NORMAL  16
// #define DMQ_PRIORITY_BAND_HIGHEST       20
// #define DMQ_PRIORITY_BAND_TIME_CRITICAL 22

/// Fallback queue size (maxQueueSize == 0) for the desktop stdlib/Win32/POSIX/Qt
/// Thread ports only. A high-water-mark safety net (not a throughput limiter) against
/// unbounded growth if the destination thread is dead/stuck -- large enough to
/// never interfere with normal desktop bursts.
#define DMQ_THREAD_DESKTOP_QUEUE_SIZE   1000

/// DMQ_ALLOCATOR: static pools instead of heap blocks. Every block comes from
/// static memory and the heap is never used; a full pool faults. Set the
/// number of blocks of each size (header included, a power of two; 0 = none).
/// Get the numbers from xalloc_print_pool_config() after running the
/// application under its heaviest load, and add headroom.
// #define DMQ_XALLOCATOR_STATIC_POOLS
// #define DMQ_XALLOC_POOL_32     16
// #define DMQ_XALLOC_POOL_64     8
// #define DMQ_XALLOC_POOL_128    4

/// DMQ_ALLOCATOR: don't give every C++ translation unit a static
/// XallocInitDestroy (one byte of RAM, a static constructor and an atexit
/// destructor each). For an embedded system that never exits: static pools are
/// then constructed on first use or by dmq::Init(), and xalloc_destroy() never
/// runs.
// #define DMQ_XALLOCATOR_NO_AUTO_INIT

/// DMQ_ALLOCATOR without static pools: max number of distinct block sizes
/// (one bucket per power-of-two size). Most applications use 8-12; raise it
/// only if xallocator faults at runtime.
#define DMQ_XALLOCATOR_MAX_ALLOCATORS   15

/// Max number of threads dmq::util::ThreadMonitor tracks (not a watchdog
/// limit: every Thread's watchdog works without it). Commented out so the old
/// name, DMQ_MAX_WATCHDOG_THREADS, still sets it when an older config uses it.
// #define DMQ_MAX_MONITOR_THREADS      16

/// How often (ms) ThreadMonitor publishes each registered thread's stats.
#define DMQ_THREAD_MONITOR_PERIOD_MS 2000

/// Queue size of ThreadMonitor's own thread (it receives almost nothing).
#define DMQ_THREAD_MONITOR_QUEUE_SIZE 10

/// A watched thread's queue wait (and Qt's heartbeat timer) is its watchdog
/// timeout divided by this: an idle thread refreshes its heartbeat this many
/// times per timeout. Higher is more margin, more wakeups. At least 2.
#define DMQ_WATCHDOG_HEARTBEAT_DIVISOR  4

/// The tick the desktop ports (stdlib, Win32, POSIX, Qt) use for the shortest
/// watchdog timeout: CreateThread() faults on one under
/// DMQ_WATCHDOG_HEARTBEAT_DIVISOR + 2 ticks (96 ms by default). A desktop OS
/// wait can last a Windows timer period (15.6 ms), and a thread can be
/// scheduled late by other processes. RTOS ports use their kernel tick.
#define DMQ_WATCHDOG_DESKTOP_TICK_MS    16

/// Linux default FaultHandler(): seconds it waits for Enter after the crash
/// report before it ends the process, only when stdin is a terminal (a
/// terminal wrapper such as xterm -e would close the window at once). A
/// daemon, service or CI run doesn't wait. 0: never wait.
#define DMQ_FAULT_EXIT_WAIT_SEC         60

/// Max threads registered for dmq::ThisThread::GetCurrent() at once on RTOS ports
/// (one per running dmq::os::Thread or custom IThread worker). Exceeding it faults.
/// Unused on desktop ports, which use thread_local storage.
#define DMQ_MAX_CURRENT_THREADS         16

/// Duplicate-detection ring buffer depth per sender and remote ID, in a
/// Participant, RemoteDispatcher or the interop DLL. A retry is caught only if
/// fewer than this many newer messages on that ID arrived since the original:
/// keep it >= msg/s per reliable ID x the ACK timeout (default 8: ~4 msg/s at a
/// 2 s timeout). Reduce on RAM-constrained targets with slow topics.
#define DMQ_SEQ_HISTORY_SIZE            8

/// Duplicate-detection histories per Participant, RemoteDispatcher or interop
/// DLL: one for each (sender node ID, remote ID) it hears, each about
/// 10 x DMQ_SEQ_HISTORY_SIZE + 24 bytes plus a map node. The node ID comes from
/// the network, so this caps what a misbehaving sender can make it hold. When
/// full, the least recently heard one is dropped; dropping one heard within
/// DMQ_SEQ_HISTORY_EXPIRY_MS reports ERR_CAPACITY_EXCEEDED, since a retry of its
/// messages can then be handled twice. Keep it >= senders x incoming remote IDs
/// per receiver. With DMQ_ALLOCATOR on a 32-bit MCU a history of the default size
/// takes a 256-byte block (64 of them: 16 KB); size DMQ_XALLOC_POOL_256 for it
/// with static pools.
#define DMQ_SEQ_HISTORY_MAX_KEYS        64

/// How long (ms) a received sequence number counts toward duplicate detection.
/// Should cover the sender's whole retry window: (retries + 1) x ACK timeout.
/// Older entries are ignored so a restarted peer's reused numbers aren't dropped.
/// Keep expiry < 65536 / (per-sender msg/s) so 16-bit sequence numbers do not wrap
/// within the window.
#define DMQ_SEQ_HISTORY_EXPIRY_MS       ((DMQ_RETRY_MONITOR_MAX_RETRIES + 1) * DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC * 1000)

/// This node's ID, sent in every message header (1-255). Give every node on a
/// network a unique ID when more than one node publishes the same topic.
/// 0 = unset (duplicates tracked by remote ID alone). Run-time override:
/// dmq::transport::DmqHeader::SetLocalNodeId().
#define DMQ_NODE_ID                     0

/// Max number of remote Participants the DataBus can hold without heap allocation.
#define DMQ_MAX_PARTICIPANTS            8

/// Default max remote peers per NetworkNode instance (fixed allocation).
/// Override per-instantiation via NetworkNode's MaxPeers template parameter.
#define DMQ_NETWORK_NODE_MAX_PEERS      4

/// Default max in- or out-topics per NetworkNode/LinkNode instance (fixed allocation).
/// Override per-instantiation via the MaxTopics template parameter.
#define DMQ_NETWORK_NODE_MAX_TOPICS         16

/// Interval (ms) between TransportMonitor::Process() sweeps in NetworkNode.
#define DMQ_NETWORK_NODE_MONITOR_PERIOD_MS  100

/// Default NetworkNode::Start() receive-thread watchdog timeout (ms); 0 = none.
#define DMQ_NETWORK_NODE_WATCHDOG_MS        30000

/// Default NetworkNode::Start() receive poll interval (ms).
#define DMQ_NETWORK_NODE_TICK_PERIOD_MS     10

/// NetworkNode receive thread's message queue capacity. A full queue faults
/// (FullPolicy::FAULT).
#define DMQ_NETWORK_NODE_QUEUE_SIZE         100

/// Default interval (ms) between TransportMonitor::Process() and ServiceLink
/// timeout sweeps in LinkNode (overridable per Start() call).
#define DMQ_LINK_NODE_MONITOR_PERIOD_MS     100

/// Default receive poll interval (ms) in LinkNode RecvMode::INTERNAL_THREAD
/// (overridable per Start() call).
#define DMQ_LINK_NODE_RECV_POLL_PERIOD_MS   5

/// ServiceLink (request/reply, extras/databus/ServiceLink.h): requests in flight
/// at once per link. A request past it fails with RequestStatus::TABLE_FULL.
/// Each pending slot holds one dmq::Semaphore, created with the link.
#define DMQ_SERVICE_MAX_PENDING         8

/// ServiceLink: services registered with AddService() per link.
#define DMQ_SERVICE_MAX_SERVICES        8

/// ServiceLink: routes added with AddRoute() (one per peer) per link.
#define DMQ_SERVICE_MAX_ROUTES          4

/// Default SpyReporter send queue: DataBus messages waiting to go to dmq-spy.
/// When it's full, new ones are dropped (counted, reported by
/// SpyReporter::OnDropped). Override per instance via SpyReporter's constructor.
#define DMQ_SPY_REPORTER_QUEUE_SIZE       64

/// Default NodeReporter send queue: heartbeat ticks and thread statistics
/// waiting to go to dmq-monitor / dmq-thread. When it's full, new ones are
/// dropped (counted, reported by NodeReporter::OnDropped). Override per
/// instance via NodeReporter's constructor.
#define DMQ_NODE_REPORTER_QUEUE_SIZE      16

/// Signal connections NodeReporter::Watch() can hold: a NetworkNode takes 4,
/// a TransportMonitor 3, a RetryMonitor 1. Exceeding it faults.
#define DMQ_NODE_REPORTER_MAX_WATCHES     16

/// Default NodeReporter heartbeat period (ms): how often a node sends its
/// heartbeat and health counters to dmq-monitor. Override per instance via
/// NodeReporter::Start().
#define DMQ_NODE_REPORTER_HEARTBEAT_MS    1000

/// Max messages drained per NetworkNode::ReceiverThread() tick (incoming-message
/// drain and per-peer ACK drain).
#define DMQ_NETWORK_NODE_MAX_WORK       20

/// Default number of retries before RetryMonitor gives up on an unacknowledged message.
#define DMQ_RETRY_MONITOR_MAX_RETRIES   3

/// Default per-message ACK timeout (seconds) for TransportMonitor.
#define DMQ_TRANSPORT_MONITOR_TIMEOUT_SEC 2

/// Max unacknowledged messages a TransportMonitor tracks at once. Past it,
/// a new message isn't tracked: Add() fails,
/// OnCapExceeded fires and the error hook gets CAP_EXCEEDED.
#define DMQ_TRANSPORT_MONITOR_MAX_PENDING 100

/// Expired messages TransportMonitor::Process() collects per pass before it
/// reports their timeouts (a stack array of this many small entries). A larger
/// backlog takes more passes in the same call; OnPendingExceeded fires.
#define DMQ_TRANSPORT_MONITOR_BATCH_SIZE 16

/// Largest serialized message (payload bytes) a remote delegate can send; a
/// larger one fails with ERR_MESSAGE_TOO_LARGE before anything is allocated.
/// At most 65535. Default 65535, or 4096 under DMQ_ALLOCATOR (at most 8181
/// there: the buffer's block must fit the allocator's largest, 16 KB).
/// Commented out: the default depends on DMQ_ALLOCATOR, and 65535 with it on
/// fails ByteWriter's static_assert. Uncomment with a value that fits.
// #define DMQ_MAX_MESSAGE_SIZE         65535

/// UDP transports: datagram buffer size (header + payload, at most 65507; keep within the link
/// MTU; embedded transports: lwIP, netconn, Zephyr, NetX), the PUB socket's
/// ACK-poll receive timeout and the SUB socket's receive timeout (how often its
/// thread can check for exit), for every UDP transport. Keep the PUB timeout
/// short: NetworkNode drains each peer's ACKs in turn and waits it out per peer.
#define DMQ_UDP_BUFFER_SIZE             1500
#define DMQ_UDP_PUB_RECV_TIMEOUT_MS     2
#define DMQ_UDP_SUB_RECV_TIMEOUT_MS     2000

/// TCP transports (ArmLwipTcpTransport, ZephyrTcpTransport, NetXTcpTransport,
/// LinuxTcpTransport, Win32TcpTransport; on Windows or Linux without an RTOS
/// port, DMQ_TCP_BUFFER_SIZE defaults to DMQ_MAX_MESSAGE_SIZE + 10 and
/// DMQ_TCP_MAX_CLIENTS to 16, which makes a transport about 131 KB: create it
/// on the heap or as a static, not on a small thread stack):
/// frame buffer size (header + payload), max simultaneous SERVER clients
/// (fixed-size slot array, zero heap), default Receive() timeout (wait for a
/// frame to start), and how long a started frame may stall mid-way before the
/// connection is dropped. Keep the frame timeout well above the network's
/// worst stall (Wi-Fi retransmits can pause a stream for hundreds of ms).
#define DMQ_TCP_BUFFER_SIZE             1536
#define DMQ_TCP_MAX_CLIENTS             4
#define DMQ_TCP_RECV_TIMEOUT_MS         100
#define DMQ_TCP_FRAME_TIMEOUT_MS        2000
/// How long a frame may wait for room in the TCP send window before the peer
/// is treated as dead and the connection shut down.
#define DMQ_TCP_SEND_TIMEOUT_MS         2000
/// TCP keepalive (0 = off): a silent peer is detected after IDLE + INTERVAL *
/// COUNT seconds. Needs LWIP_TCP_KEEPALIVE=1 (lwIP), CONFIG_NET_TCP_KEEPALIVE=y
/// (Zephyr) or NX_ENABLE_TCP_KEEPALIVE (NetX, which uses its own timing).
#define DMQ_TCP_KEEPALIVE_IDLE_S        0
#define DMQ_TCP_KEEPALIVE_INTERVAL_S    1
#define DMQ_TCP_KEEPALIVE_COUNT         3

/// NetX transports: datagrams NetX queues on a NetXUdpTransport socket before
/// it drops new ones (raise for bursts a slow receive thread can't keep up
/// with; each one holds a packet from the pool); connections NetX queues on a
/// NetXTcpTransport SERVER's port before it refuses new ones; and how long a
/// NetXTcpTransport CLIENT's Create() waits to connect (per transport:
/// SetConnectTimeout()).
#define DMQ_NETX_UDP_QUEUE_MAX          5
#define DMQ_NETX_TCP_LISTEN_QUEUE       5
#define DMQ_NETX_TCP_CONNECT_TIMEOUT_MS 2000

/// Framed stream transports (FramedStreamTransport: Stm32UartTransport,
/// SerialTransport, any UART/USB-CDC link): RX ring buffer bytes (absorbs
/// bursts between reads), max payload per frame (both ends must agree),
/// blocking transmit timeout per frame (raise for low baud rates or large
/// payloads), the most Receive() waits for the rest of a frame once its marker
/// has arrived, and how long Receive() waits for a frame to start before
/// returning RECEIVE_NO_DATA (so its thread can check for exit).
#define DMQ_UART_RX_RING_SIZE           1024
#define DMQ_UART_MAX_PAYLOAD            512
#define DMQ_UART_TX_TIMEOUT_MS          500
#define DMQ_UART_FRAME_TIMEOUT_MS       100
#define DMQ_UART_RECV_TIMEOUT_MS        100

/// PC serial port transport (SerialTransport): max payload per frame. Both ends
/// must agree: a larger frame from the peer is dropped and counted.
#define DMQ_SERIAL_MAX_PAYLOAD          4096

/// Shared-memory ring transport (ShmRingTransport, two cores or two processes):
/// slots per direction (a power of 2; a full ring fails Send()), max payload
/// bytes per message (both sides must agree: the region's layout depends on it),
/// and the most Receive() blocks for data when a signal (IShmSignal) is
/// attached. Footprint: about 2 x SLOT_COUNT x (MAX_PAYLOAD + 10) bytes,
/// plus a few hundred bytes of indices.
#define DMQ_SHM_SLOT_COUNT              16
#define DMQ_SHM_MAX_PAYLOAD             256
#define DMQ_SHM_RECV_TIMEOUT_MS         100

/// OpenAMP / Linux RPMsg transports (OpenAmpRpmsgTransport, LinuxRpmsgTransport):
/// max payload per datagram (default 486 = 512-byte RPMsg buffer - 16-byte RPMsg
/// header - 10-byte DmqHeader), MCU RX SpscRing slot count (power of 2, >= 2),
/// and the default Receive() wait timeout.
/// Footprint per MCU instance: about RX_SLOTS x (MAX_PAYLOAD + 12) + 2 x MAX_PAYLOAD
/// bytes (~9 KB at defaults); reduce RX_SLOTS or MAX_PAYLOAD on tight MCUs.
#define DMQ_RPMSG_MAX_PAYLOAD           486
#define DMQ_RPMSG_RX_SLOTS              16
#define DMQ_RPMSG_RECV_TIMEOUT_MS       100
/// LinuxRpmsgTransport::Send(): the most it waits for room when the vring to
/// the MCU is full (the MCU isn't reading); then it fails with
/// RPMSG_ERR_SEND_FAILED instead of blocking Close() and the sender for good.
#define DMQ_RPMSG_SEND_TIMEOUT_MS       100

// CAN / ISO-TP transport (IsoTpTransport)
#define DMQ_CAN_MAX_PAYLOAD             512
#define DMQ_CAN_RECV_TIMEOUT_MS         100
#define DMQ_CAN_FC_TIMEOUT_MS           1000
#define DMQ_CAN_CF_TIMEOUT_MS           1000
#define DMQ_CAN_BLOCK_SIZE              8
#define DMQ_CAN_STMIN_MS                0
/// Completed messages IsoTpTransport holds for Receive() (>= 2). Each slot
/// is DMQ_CAN_MAX_PAYLOAD + 10 bytes. While it is full, a new multi-frame
/// message is held with Flow Control WAIT; a Single Frame is dropped and
/// reported (CAN_ERR_RX_QUEUE_FULL).
#define DMQ_CAN_RX_QUEUE_DEPTH          2
/// ISO-TP N_WFTmax: Flow Control WAIT frames a Send() accepts in a row, and
/// sends while its receive queue is full before refusing with OVFLW (0..255).
#define DMQ_CAN_MAX_WAIT_FRAMES         10
/// How long a CAN adapter's SendFrame() waits for a free TX mailbox or
/// queue slot (ms).
#define DMQ_CAN_TX_TIMEOUT_MS           20
/// RX frames buffered per STM32 CAN adapter and per CanLoopbackDemux
/// endpoint (power of 2). A full ring drops the frame and counts it.
#define DMQ_CAN_RX_SLOTS                32

/// serialize (msg_serialize.h, DMQ_SERIALIZE_SERIALIZE): max string length and max
/// container element count, on write and on read. Both must be <= 65535 (16-bit
/// length field on the wire). Raising them also raises how much a received message
/// can make the receiver allocate.
#define DMQ_SERIALIZE_MAX_STRING_SIZE   1024
#define DMQ_SERIALIZE_MAX_CONTAINER_SIZE 64

/// serialize: max depth of serialize::I objects nested inside each other.
#define DMQ_SERIALIZE_MAX_NESTING       5

/// serialize: define to skip the compile-time rejection of unsupported std
/// containers (std::deque, std::unordered_map, ...) and the headers it includes.
// #define DMQ_SERIALIZE_NO_CONTAINER_CHECK

#endif // DMQ_DELEGATEMQ_CONFIG_H
