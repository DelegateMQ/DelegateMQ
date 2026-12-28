#ifndef TRANSPORT_H
#define TRANSPORT_H

/// @file transport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief ZeroMQ transport (PUB/SUB sockets over TCP).

#include "delegate-mq/DelegateMQ.h"

using SampleTransport = dmq::transport::ZeroMqTransport;

/// 0: no acknowledgments. A PUB socket has no return path for them, and
/// ZeroMQ queues and reconnects on its own.
#define SAMPLE_ACKS 0

/// 1: create the Sender (PUB, binds) before the Receiver (SUB, connects).
#define SAMPLE_SENDER_FIRST 1

/// How long Receive() waits on either end. The Receiver polls every 50 ms, so
/// a wait must be shorter than that (the default is 100 ms).
const std::chrono::milliseconds SAMPLE_RECV_TIMEOUT(10);

inline int CreateSenderTransport(SampleTransport& transport)
{
    const int err = transport.Create(SampleTransport::Type::PUB, "tcp://*:5555");
    if (err == 0)
        transport.SetRecvTimeout(SAMPLE_RECV_TIMEOUT);
    return err;
}

inline int CreateReceiverTransport(SampleTransport& transport)
{
    const int err = transport.Create(SampleTransport::Type::SUB, "tcp://localhost:5555");
    if (err == 0)
        transport.SetRecvTimeout(SAMPLE_RECV_TIMEOUT);
    return err;
}

#endif
