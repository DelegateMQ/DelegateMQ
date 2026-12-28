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

/// How long Receive() waits on either end. The Receiver polls every 50 ms and
/// the Sender reads ACKs after each 50 ms send, so a wait must be shorter than
/// that. Set after Create(): the UDP Create() sets its own default (2 s for
/// SUB), and its SetRecvTimeout() needs an open socket.
const std::chrono::milliseconds SAMPLE_RECV_TIMEOUT(10);

#if defined(SAMPLE_ZEPHYR_TCP)

using SampleTransport = dmq::transport::TcpTransport;

inline int CreateSenderTransport(SampleTransport& transport)
{
    // Connects to the Receiver's server socket
    const int err = transport.Create(SampleTransport::Type::CLIENT, "127.0.0.1", 28080);
    if (err == 0)
        transport.SetRecvTimeout(SAMPLE_RECV_TIMEOUT);
    return err;
}

inline int CreateReceiverTransport(SampleTransport& transport)
{
    const int err = transport.Create(SampleTransport::Type::SERVER, "127.0.0.1", 28080);
    if (err == 0)
        transport.SetRecvTimeout(SAMPLE_RECV_TIMEOUT);
    return err;
}

#else

using SampleTransport = dmq::transport::UdpTransport;

inline int CreateSenderTransport(SampleTransport& transport)
{
    const int err = transport.Create(SampleTransport::Type::PUB, "127.0.0.1", 8080);
    if (err == 0 && !transport.SetRecvTimeout(SAMPLE_RECV_TIMEOUT))
        return -1;   // Zephyr refused the timeout (the transport logs why)
    return err;
}

inline int CreateReceiverTransport(SampleTransport& transport)
{
    const int err = transport.Create(SampleTransport::Type::SUB, "127.0.0.1", 8080);
    if (err == 0 && !transport.SetRecvTimeout(SAMPLE_RECV_TIMEOUT))
        return -1;   // Zephyr refused the timeout (the transport logs why)
    return err;
}

#endif

#endif // TRANSPORT_H
