#ifndef TRANSPORT_H
#define TRANSPORT_H

/// @file transport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
///
/// @brief Windows named pipe transport (Windows only).

#include "delegate-mq/DelegateMQ.h"

using SampleTransport = dmq::transport::Win32PipeTransport;

/// 0: no acknowledgments; a pipe is a reliable local connection.
#define SAMPLE_ACKS 0

/// 1: create the Sender before the Receiver.
#define SAMPLE_SENDER_FIRST 0

/// How long Receive() waits on either end. The Receiver polls every 50 ms, so
/// a wait must be shorter than that (the pipe default is 100 ms).
const std::chrono::milliseconds SAMPLE_RECV_TIMEOUT(10);

inline int CreateSenderTransport(SampleTransport& transport)
{
    const int err = transport.Create(SampleTransport::Type::PUB, TEXT("\\\\.\\pipe\\pipedelegate"));
    if (err == 0)
        transport.SetRecvTimeout(SAMPLE_RECV_TIMEOUT);
    return err;
}

inline int CreateReceiverTransport(SampleTransport& transport)
{
    const int err = transport.Create(SampleTransport::Type::SUB, TEXT("\\\\.\\pipe\\pipedelegate"));
    if (err == 0)
        transport.SetRecvTimeout(SAMPLE_RECV_TIMEOUT);
    return err;
}

#endif
