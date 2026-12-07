#ifndef TRANSPORT_H
#define TRANSPORT_H

/// @file transport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief The transport Sender and Receiver use: ZephyrUdpTransport (PUB/SUB),
/// or with SAMPLE_ZEPHYR_TCP (CMake -DZEPHYR_TCP=ON) ZephyrTcpTransport, the
/// Receiver a server and the Sender its client. Both over Zephyr's own
/// network stack and its 127.0.0.1 loopback interface.

#include "delegate-mq/DelegateMQ.h"
#include <chrono>

#if defined(SAMPLE_ZEPHYR_TCP)

using SampleTransport = dmq::transport::TcpTransport;

inline int CreateSenderTransport(SampleTransport& transport)
{
    // Connects to the Receiver's server socket
    return transport.Create(SampleTransport::Type::CLIENT, "127.0.0.1", 28080);
}

inline int CreateReceiverTransport(SampleTransport& transport)
{
    // Receive() is polled every 50 ms: keep each wait shorter than that
    transport.SetRecvTimeout(std::chrono::milliseconds(10));
    return transport.Create(SampleTransport::Type::SERVER, "127.0.0.1", 28080);
}

#else

using SampleTransport = dmq::transport::UdpTransport;

inline int CreateSenderTransport(SampleTransport& transport)
{
    return transport.Create(SampleTransport::Type::PUB, "127.0.0.1", 8080);
}

inline int CreateReceiverTransport(SampleTransport& transport)
{
    return transport.Create(SampleTransport::Type::SUB, "127.0.0.1", 8080);
}

#endif

#endif // TRANSPORT_H
