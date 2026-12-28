#ifndef TRANSPORT_H
#define TRANSPORT_H

/// @file transport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief UDP transport (Linux or Win32 sockets, picked by the build).
///
/// UDP can lose messages, so this transport is used with acknowledgments:
/// the sender wraps it in a ReliableTransport (see sender.h) that resends a
/// message until the receiver acknowledges it.

#include "delegate-mq/DelegateMQ.h"

/// The transport class: dmq::transport::LinuxUdpTransport or Win32UdpTransport
using SampleTransport = dmq::transport::UdpTransport;

/// 1: the receiver acknowledges each message, and the sender retries
/// unacknowledged ones (TransportMonitor, RetryMonitor, ReliableTransport).
#define SAMPLE_ACKS 1

/// 1: create the Sender before the Receiver.
#define SAMPLE_SENDER_FIRST 0

/// How long Receive() waits on either end. The Receiver polls every 50 ms and
/// the Sender reads ACKs after each 50 ms send, so a wait must be shorter than
/// that (a SUB socket's default is 2 s).
const std::chrono::milliseconds SAMPLE_RECV_TIMEOUT(10);

inline int CreateSenderTransport(SampleTransport& transport)
{
    const int err = transport.Create(SampleTransport::Type::PUB, "127.0.0.1", 8080);
    if (err == 0)
        transport.SetRecvTimeout(SAMPLE_RECV_TIMEOUT);
    return err;
}

inline int CreateReceiverTransport(SampleTransport& transport)
{
    const int err = transport.Create(SampleTransport::Type::SUB, "127.0.0.1", 8080);
    if (err == 0)
        transport.SetRecvTimeout(SAMPLE_RECV_TIMEOUT);
    return err;
}

#endif
