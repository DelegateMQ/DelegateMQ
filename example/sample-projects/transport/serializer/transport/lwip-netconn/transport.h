#ifndef TRANSPORT_H
#define TRANSPORT_H

/// @file transport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2026.
///
/// @brief UDP over the lwIP stack's netconn API (ArmLwipNetconnUdpTransport),
/// on the host.
///
/// As the lwip build (same lwIP setup: transport/lwip/lwipopts.h and
/// lwip_init.h), but through lwIP's netconn API instead of its socket API.

#include "delegate-mq/DelegateMQ.h"
#include "lwip_init.h"

/// dmq::transport::NetconnUdpTransport from ArmLwipNetconnUdpTransport.h
using SampleTransport = dmq::transport::NetconnUdpTransport;

/// 1: the receiver acknowledges each message, and the sender retries
/// unacknowledged ones (TransportMonitor, RetryMonitor, ReliableTransport).
#define SAMPLE_ACKS 1

/// 1: create the Sender before the Receiver.
#define SAMPLE_SENDER_FIRST 0

/// How long Receive() waits on either end. The Receiver polls every 50 ms and
/// the Sender reads ACKs after each 50 ms send, so a wait must be shorter than
/// that (a SUB netconn's default is 2 s).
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
