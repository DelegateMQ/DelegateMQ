#ifndef RECEIVER_H
#define RECEIVER_H

/// @file main.cpp
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
/// 
/// @brief ZeroMQ with remote delegates examples. 

#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include "data.h"
#include "transport.h"

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace dmq::transport;
using namespace dmq::serialization;
using namespace std;

/// @brief Receiver receives data from the Sender.
class Receiver
{
public:
    Receiver(DelegateRemoteId id) :
        m_id(id),
        m_thread("Receiver"),
        m_transportMonitor(std::chrono::milliseconds(500))
    {
        // Link Monitor (For ACK management)
        m_transport.SetTransportMonitor(&m_transportMonitor);

        // Set the delegate interfaces
        m_recvDelegate = MakeDelegate(this, &Receiver::DataUpdate, id);
        m_recvDelegate.SetStream(&m_argStream);
        m_recvDelegate.SetSerializer(&m_serializer);

        // Set the transport. A failure is reported here and through
        // IsCreated(); the transport logs the detail.
        m_createErr = CreateReceiverTransport(m_transport);
        if (m_createErr != 0)
            std::cout << "Receiver: transport Create() failed (" << m_createErr << ")" << std::endl;

        // Create the receiver thread
        m_thread.CreateThread();
    }

    /// false if the transport failed to open: nothing would be received
    bool IsCreated() const { return m_createErr == 0; }

    ~Receiver()
    {
        m_thread.ExitThread();
        m_recvDelegate = nullptr;
    }

    void Start()
    {
        // Start a timer to poll data
        m_recvTimerConn = m_recvTimer.OnExpired.Connect(MakeDelegate(this, &Receiver::Poll, m_thread));
        m_recvTimer.Start(std::chrono::milliseconds(50));
    }

    void Stop()
    {
        m_recvTimerConn.Disconnect();
        m_recvTimer.Stop();
        m_thread.ExitThread();
        m_recvTimer.Stop();
    }

private:
    // Poll called periodically on m_thread context
    void Poll()
    {
        // Get incoming data
        dmq::ByteReader arg_data;
        DmqHeader header;
        int error = m_transport.Receive(arg_data, header);

        // Incoming remote delegate data arrived?
        if (!error && arg_data.size() > 0)
        {
            // Invoke the receiver target function with the sender's argument data
            m_recvDelegate.Invoke(arg_data);
        }

        // Process monitor (Optional on receiver unless sending responses)
        m_transportMonitor.Process();
    }

    // Receiver target function called when sender remote delegate is invoked
    void DataUpdate(Data& data, DataAux& dataAux)
    {
        if (data.dataPoints.size() > 0)
            cout << data.msg << " " << data.dataPoints[0].x << " " << data.dataPoints[0].y << " " << dataAux.auxMsg << endl;
        else
            cout << "DataUpdate incoming data error!" << endl;
    }

    DelegateRemoteId m_id = INVALID_REMOTE_ID;
    int m_createErr = 0;
    Thread m_thread;
    Timer m_recvTimer;
    dmq::ScopedConnection m_recvTimerConn;

    dmq::ByteWriter m_argStream;
    SampleTransport m_transport;
    Serializer<void(Data&, DataAux&)> m_serializer;
    TransportMonitor m_transportMonitor; // Tracks sequence numbers

    // Receiver remote delegate
    DelegateMemberRemote<Receiver, void(Data&, DataAux&)> m_recvDelegate;
};

#endif
