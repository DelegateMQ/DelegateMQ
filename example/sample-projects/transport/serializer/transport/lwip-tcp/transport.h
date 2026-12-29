#ifndef TRANSPORT_H
#define TRANSPORT_H

/// @file transport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief TCP over the lwIP stack's socket API (ArmLwipTcpTransport), on the host.
///
/// The transport an lwIP board uses for TCP, run here on lwIP's own Unix port
/// (contrib/ports/unix: lwIP threads are pthreads) and its loopback interface
/// (127.0.0.1). Segments go through lwIP's TCP/IP code, not the host's
/// network stack. lwIP's options are in ../lwip/lwipopts.h (TCP on with
/// SAMPLE_LWIP_TCP); ../lwip/lwip_init.h starts lwIP.

#include "delegate-mq/DelegateMQ.h"
#include "lwip_init.h"

/// dmq::transport::TcpTransport from ArmLwipTcpTransport.h
using SampleTransport = dmq::transport::TcpTransport;

/// 1: the receiver acknowledges each message, and the sender retries
/// unacknowledged ones (TransportMonitor, RetryMonitor, ReliableTransport).
#define SAMPLE_ACKS 1

/// 1: create the Sender before the Receiver.
#define SAMPLE_SENDER_FIRST 0

/// How long Receive() waits on either end. The Receiver polls every 50 ms and
/// the Sender reads ACKs after each 50 ms send, so a wait must be shorter than
/// that (the TCP default is 100 ms).
const std::chrono::milliseconds SAMPLE_RECV_TIMEOUT(10);

inline int CreateSenderTransport(SampleTransport& transport)
{
    // Connects to the receiver's server socket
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

#endif
